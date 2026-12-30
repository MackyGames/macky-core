#include "macky/win32_keyboard.hpp"
#include "macky/win32_registry.hpp"
#include "x86_shims_locale.hpp"
#include "macky/host_dialog.hpp"
#include "macky/dev_console.hpp"
#include "macky/mac_metadata.hpp"
#include "macky/x86_hybrid.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"
#include "x86_shims_sync.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace macky {

namespace {
// Live MapViewOfFile views: guest address -> where it goes back to.
struct MappedView {
    int fd = -1;        // private dup of the file; -1 for an anonymous mapping
    uint64_t off = 0;   // file offset of the view's first byte
    uint32_t len = 0;
    bool write = false; // FILE_MAP_WRITE (a COPY view never reaches the file)
};
std::mutex g_views_mu;
std::map<uint32_t, MappedView> g_views;

// Writes [from, from + n) of a write view back to the file.
bool FlushMappedView(X86HybridExecutor& exec, uint32_t base, const MappedView& v, uint32_t from, uint32_t n) {
    if (!v.write || v.fd < 0 || n == 0) return true;
    std::vector<uint8_t> buf(std::min<uint32_t>(n, 4u << 20));
    for (uint32_t done = 0; done < n;) {
        const uint32_t chunk = std::min<uint32_t>(static_cast<uint32_t>(buf.size()), n - done);
        if (!exec.ReadGuestBytes(base + from + done, buf.data(), chunk)) return false;
        if (::pwrite(v.fd, buf.data(), chunk, static_cast<off_t>(v.off + from + done)) != static_cast<ssize_t>(chunk)) return false;
        done += chunk;
    }
    return true;
}
} // namespace

namespace {
// Guest wall clock: the host's real date when the shims are registered, advanced by the virtual
// clock, so GetSystemTimeAsFileTime / GetSystemTime / GetLocalTime (and the CRT's time(), which
// reads the first) move at the same rate as GetTickCount and QueryPerformanceCounter.
// It used to be a constant: Sims2EP9's unique-ID generator (0x407c7d: `while (time(NULL) <
// next) Sleep(250 ms)`, then next = time() + 1) gives one ID per wall-clock second, so the
// second ID of a session ("Creating Pets", N001_SuburbNNN) spun in that loop forever.
constexpr uint64_t kUnixEpochAsFileTime = 116444736000000000ull; // 1970-01-01 in 100 ns since 1601
struct GuestWallClock {
    uint64_t base_ft = 0;  // UTC FILETIME at virtual time 0
    int32_t bias_min = 0;  // TIME_ZONE_INFORMATION.Bias: UTC = local + bias (minutes)
};
GuestWallClock MakeGuestWallClock() {
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    GuestWallClock c;
    c.base_ft = kUnixEpochAsFileTime + static_cast<uint64_t>(now.tv_sec) * 10000000ull + static_cast<uint64_t>(now.tv_nsec) / 100u;
    tm local{};
    const time_t secs = now.tv_sec;
    localtime_r(&secs, &local);
    c.bias_min = static_cast<int32_t>(-local.tm_gmtoff / 60);
    return c;
}
uint64_t GuestFileTimeNow(const GuestWallClock& c, X86HybridExecutor& exec) {
    return c.base_ft + exec.VirtualMicros() * 10ull;
}
// FILETIME -> SYSTEMTIME {year, month, day-of-week, day, hour, minute, second, ms}.
void FileTimeToSystemTimeWords(uint64_t ft, uint16_t st[8]) {
    const uint64_t since_epoch = ft > kUnixEpochAsFileTime ? ft - kUnixEpochAsFileTime : 0u;
    const time_t secs = static_cast<time_t>(since_epoch / 10000000ull);
    tm t{};
    gmtime_r(&secs, &t);
    st[0] = static_cast<uint16_t>(t.tm_year + 1900);
    st[1] = static_cast<uint16_t>(t.tm_mon + 1);
    st[2] = static_cast<uint16_t>(t.tm_wday);
    st[3] = static_cast<uint16_t>(t.tm_mday);
    st[4] = static_cast<uint16_t>(t.tm_hour);
    st[5] = static_cast<uint16_t>(t.tm_min);
    st[6] = static_cast<uint16_t>(t.tm_sec);
    st[7] = static_cast<uint16_t>((since_epoch / 10000ull) % 1000ull);
}

// MACKY_TRACE_FILES=1 prints every guest CreateFile path and the resulting handle.
bool TraceFiles() {
    static const bool on = [] { const char* v = std::getenv("MACKY_TRACE_FILES"); return v && *v && *v != '0'; }();
    return on;
}
constexpr uint32_t kReturnSentinel = 0xDEAD0000u;

// FILETIME (100 ns since 1601) of a host timespec.
uint64_t TimespecToFileTime(const timespec& ts) {
    return static_cast<uint64_t>(116444736000000000ll + static_cast<int64_t>(ts.tv_sec) * 10000000ll + ts.tv_nsec / 100);
}

// Runs (callback, value) pairs one after the other with CallGuest, then `last`. Used for the FlsAlloc
// callbacks (thread exit, FlsFree). Each step is chained from the previous one's `done`, as CallGuest allows.
struct FlsCallbackRun {
    std::vector<std::pair<uint32_t, uint32_t>> items;
    size_t next = 0;
    X86HybridExecutor::GuestCallDone last;
};
void StepFlsCallbackRun(const std::shared_ptr<FlsCallbackRun>& run, HybridCpuState& cpu, X86HybridExecutor& exec) {
    if (run->next >= run->items.size()) {
        if (run->last) run->last(cpu, exec);
        return;
    }
    const auto [fn, value] = run->items[run->next++];
    exec.CallGuest(fn, {value}, [run](HybridCpuState& c, X86HybridExecutor& e) { StepFlsCallbackRun(run, c, e); });
}

// MACKY_TRACE_VALLOC_BT=<step>: from that virtual step on, every VirtualAlloc and every
// HeapAlloc/HeapReAlloc of 64 KB or more prints its guest call stack (ebp chain, then a raw scan
// for image return addresses, which also crosses lifted frames), and the address space stats
// are printed every 5,000M steps. It found the change-notification leak below.
uint64_t TraceAllocFrom() {
    static const uint64_t v = [] { const char* e = std::getenv("MACKY_TRACE_VALLOC_BT"); return e ? std::strtoull(e, nullptr, 0) : UINT64_MAX; }();
    return v;
}
void TraceAlloc(X86HybridExecutor& exec, const HybridCpuState& cpu, const char* tag, uint32_t a, uint32_t b) {
    static uint64_t next_stats = 0;
    if (exec.CurrentStep() >= next_stats) {
        std::fprintf(stderr, "[allocbt] step=%llu ", static_cast<unsigned long long>(exec.CurrentStep()));
        exec.PrintAddressSpaceStats();
        next_stats = exec.CurrentStep() + 5000000000ull;
    }
    std::fprintf(stderr, "[allocbt] %s step=%llu tid=%u a=0x%x b=0x%x ret=0x%08x ebp=0x%08x |", tag,
                 static_cast<unsigned long long>(exec.CurrentStep()), exec.CurrentThreadId(), a, b, exec.ImportReturnAddress(), cpu.regs[5]);
    uint32_t fp = cpu.regs[5];
    for (int i = 0; i < 12 && fp; ++i) {
        uint32_t next = 0, ret = 0;
        if (!exec.ReadGuestU32(fp, next) || !exec.ReadGuestU32(fp + 4, ret)) break;
        std::fprintf(stderr, " 0x%08x", ret);
        if (next <= fp) break;
        fp = next;
    }
    std::fprintf(stderr, " || stk:");
    const uint32_t img_lo = exec.ImageBase(), img_hi = img_lo + exec.ImageSize();
    for (uint32_t i = 0; i < 64; ++i) {
        uint32_t v = 0;
        if (!exec.ReadGuestU32(cpu.regs[4] + i * 4, v)) break;
        if (v >= img_lo && v < img_hi) std::fprintf(stderr, " %u:0x%08x", i, v);
    }
    std::fprintf(stderr, "\n");
}

// Guest UTF-16 string -> UTF-8 (host paths are UTF-8; surrogate pairs included).
std::string ReadGuestWideUtf8(X86HybridExecutor& exec, uint32_t va, uint32_t max_chars = 4096) {
    std::string out;
    if (!va) return out;
    for (uint32_t i = 0; i < max_chars; ++i) {
        uint16_t ch = 0;
        if (!exec.ReadGuestBytes(va + i * 2u, &ch, 2) || ch == 0) break;
        uint32_t cp = ch;
        if (ch >= 0xD800u && ch < 0xDC00u) {
            uint16_t lo = 0;
            if (exec.ReadGuestBytes(va + (i + 1) * 2u, &lo, 2) && lo >= 0xDC00u && lo < 0xE000u) {
                cp = 0x10000u + ((ch - 0xD800u) << 10) + (lo - 0xDC00u);
                ++i;
            }
        }
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

// UTF-8 (host file name) -> UTF-16; invalid bytes pass through as Latin-1.
std::vector<uint16_t> Utf8ToUtf16(const std::string& s) {
    std::vector<uint16_t> out;
    for (size_t i = 0; i < s.size();) {
        const auto b = static_cast<unsigned char>(s[i]);
        uint32_t cp = b;
        size_t len = 1;
        if (b >= 0xF0u && i + 3 < s.size()) {
            cp = ((b & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            len = 4;
        } else if (b >= 0xE0u && i + 2 < s.size()) {
            cp = ((b & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            len = 3;
        } else if (b >= 0xC0u && i + 1 < s.size()) {
            cp = ((b & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            len = 2;
        }
        if (cp >= 0x10000u) {
            cp -= 0x10000u;
            out.push_back(static_cast<uint16_t>(0xD800u + (cp >> 10)));
            out.push_back(static_cast<uint16_t>(0xDC00u + (cp & 0x3FFu)));
        } else {
            out.push_back(static_cast<uint16_t>(cp));
        }
        i += len;
    }
    return out;
}

// The LoadLibrary / GetModuleHandle / GetProcAddress family lives in x86_guest_modules.cpp.
} // namespace

uint8_t* X86HybridExecutor::ThreadTebBytes(size_t idx) {
    if (idx >= threads_.size()) return nullptr;
    if (idx == current_thread_idx_) return TebHost();
    auto& page = threads_[idx].teb_page; // empty = a thread that never ran apart from the live page
    return page.size() == kTebPageSize ? page.data() : nullptr;
}

void X86HybridExecutor::ClearFlsSlotInAllThreads(uint32_t index) {
    for (size_t i = 0; i < threads_.size(); ++i) {
        const uint8_t* teb = ThreadTebBytes(i);
        if (!teb) continue;
        uint32_t arr = 0;
        std::memcpy(&arr, teb + kTebFlsData, 4);
        if (arr) WriteGuestU32(arr + index * 4u, 0u);
    }
}

void X86HybridExecutor::ClearTlsSlotInAllThreads(uint32_t index) {
    for (size_t i = 0; i < threads_.size(); ++i) {
        uint8_t* teb = ThreadTebBytes(i);
        if (!teb) continue;
        const uint32_t zero = 0;
        std::memcpy(teb + kTebTlsSlots + index * 4u, &zero, 4);
    }
}

bool X86HybridExecutor::StartFlsThreadExitCallbacks(HybridCpuState& cpu) {
    const uint8_t* teb = ThreadTebBytes(current_thread_idx_);
    if (!teb) return false;
    uint32_t arr = 0;
    std::memcpy(&arr, teb + kTebFlsData, 4);
    if (!arr) return false;
    auto run = std::make_shared<FlsCallbackRun>();
    for (uint32_t i = 0; i < kFlsSlots; ++i) {
        uint32_t v = 0;
        if (!ReadGuestU32(arr + i * 4u, v) || v == 0) continue;
        WriteGuestU32(arr + i * 4u, 0u); // Windows clears the value before it calls the callback
        if (fls_.used[i] && fls_.callback[i]) run->items.emplace_back(fls_.callback[i], v);
    }
    if (run->items.empty()) return false;
    const uint32_t eax = cpu.regs[0]; // the thread's exit code survives the callbacks
    run->last = [eax](HybridCpuState& c, X86HybridExecutor&) { c.regs[0] = eax; };
    StepFlsCallbackRun(run, cpu, *this); // queues the first CallGuest
    FinishImportReturn(cpu, kReturnSentinel); // runs it; after the last one the thread is back at the sentinel
    return true;
}

void X86HybridExecutor::RegisterKernelShims() {
    RegisterImportHandler("CreateFileA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a0, a1, a2, a3, a4, a5, a6;
        if (!exec.Pop32(cpu, a0) || !exec.Pop32(cpu, a1) || !exec.Pop32(cpu, a2) ||
            !exec.Pop32(cpu, a3) || !exec.Pop32(cpu, a4) || !exec.Pop32(cpu, a5) || !exec.Pop32(cpu, a6)) {
            return false;
        }
        (void)a3; (void)a6;
        const std::string path = exec.ReadGuestCString(a0);
        HANDLE h = CreateFileA(path.c_str(), a1, a2, nullptr, a4, a5, nullptr);
        cpu.regs[0] = RegisterGuestHandle(h);
        if (TraceFiles()) std::fprintf(stderr, "[file] CreateFile '%s' -> 0x%08x\n", path.c_str(), cpu.regs[0]);
        return true;
    });

    RegisterImportHandler("CreateFileW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a0, a1, a2, a3, a4, a5, a6;
        if (!exec.Pop32(cpu, a0) || !exec.Pop32(cpu, a1) || !exec.Pop32(cpu, a2) ||
            !exec.Pop32(cpu, a3) || !exec.Pop32(cpu, a4) || !exec.Pop32(cpu, a5) || !exec.Pop32(cpu, a6)) {
            return false;
        }
        (void)a3; (void)a6;
        std::string path;
        if (a0 != 0) {
            for (uint32_t i = 0; i < 4096; ++i) {
                uint16_t ch = 0;
                if (!exec.ReadGuestBytes(a0 + i * 2, &ch, 2) || ch == 0) break;
                if (ch < 0x80) {
                    path.push_back(static_cast<char>(ch));
                } else if (ch < 0x800) {
                    path.push_back(static_cast<char>(0xC0 | (ch >> 6)));
                    path.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
                } else {
                    path.push_back(static_cast<char>(0xE0 | (ch >> 12)));
                    path.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
                    path.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
                }
            }
        }
        HANDLE h = CreateFileA(path.c_str(), a1, a2, nullptr, a4, a5, nullptr);
        cpu.regs[0] = RegisterGuestHandle(h);
        if (TraceFiles()) std::fprintf(stderr, "[file] CreateFile '%s' -> 0x%08x\n", path.c_str(), cpu.regs[0]);
        return true;
    });

    RegisterImportHandler("GetFileVersionInfoSizeA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t fn = 0, handle_va = 0;
        if (!exec.Pop32(cpu, fn) || !exec.Pop32(cpu, handle_va)) return false;
        (void)fn;
        if (handle_va) exec.WriteGuestU32(handle_va, 0u);
        cpu.regs[0] = 0u;
        return true;
    });
    RegisterImportHandler("GetFileVersionInfoSizeW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t fn = 0, handle_va = 0;
        if (!exec.Pop32(cpu, fn) || !exec.Pop32(cpu, handle_va)) return false;
        (void)fn;
        if (handle_va) exec.WriteGuestU32(handle_va, 0u);
        cpu.regs[0] = 0u;
        return true;
    });
    RegisterImportHandler("GetFileVersionInfoA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t fn = 0, h = 0, len = 0, data = 0;
        if (!exec.Pop32(cpu, fn) || !exec.Pop32(cpu, h) || !exec.Pop32(cpu, len) || !exec.Pop32(cpu, data)) return false;
        (void)fn; (void)h; (void)len; (void)data;
        cpu.regs[0] = 0u;
        return true;
    });
    RegisterImportHandler("GetFileVersionInfoW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t fn = 0, h = 0, len = 0, data = 0;
        if (!exec.Pop32(cpu, fn) || !exec.Pop32(cpu, h) || !exec.Pop32(cpu, len) || !exec.Pop32(cpu, data)) return false;
        (void)fn; (void)h; (void)len; (void)data;
        cpu.regs[0] = 0u;
        return true;
    });
    RegisterImportHandler("VerQueryValueA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t blk = 0, sub = 0, buf = 0, len_va = 0;
        if (!exec.Pop32(cpu, blk) || !exec.Pop32(cpu, sub) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, len_va)) return false;
        (void)blk; (void)sub; (void)buf; (void)len_va;
        cpu.regs[0] = 0u;
        return true;
    });
    RegisterImportHandler("VerQueryValueW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t blk = 0, sub = 0, buf = 0, len_va = 0;
        if (!exec.Pop32(cpu, blk) || !exec.Pop32(cpu, sub) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, len_va)) return false;
        (void)blk; (void)sub; (void)buf; (void)len_va;
        cpu.regs[0] = 0u;
        return true;
    });
    RegisterImportHandler("SymInitialize", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t proc = 0, path = 0, invade = 0;
        if (!exec.Pop32(cpu, proc) || !exec.Pop32(cpu, path) || !exec.Pop32(cpu, invade)) return false;
        (void)proc; (void)path; (void)invade;
        cpu.regs[0] = 0u; // FALSE: skip external dbghelp symbol loading
        return true;
    });
    RegisterImportHandler("SymSetOptions", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t opts = 0;
        if (!exec.Pop32(cpu, opts)) return false;
        cpu.regs[0] = opts;
        return true;
    });
    RegisterImportHandler("SymGetOptions", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0u;
        return true;
    });
    RegisterImportHandler("SymCleanup", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t proc = 0;
        if (!exec.Pop32(cpu, proc)) return false;
        (void)proc;
        cpu.regs[0] = 1u;
        return true;
    });

    RegisterImportHandler("VirtualProtect", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t addr = 0, sz = 0, new_prot = 0, old_prot_va = 0;
        if (!exec.Pop32(cpu, addr) || !exec.Pop32(cpu, sz) || !exec.Pop32(cpu, new_prot) || !exec.Pop32(cpu, old_prot_va)) return false;
        (void)addr; (void)sz; (void)new_prot;
        if (old_prot_va) exec.WriteGuestU32(old_prot_va, 0x20u); // PAGE_EXECUTE_READ
        cpu.regs[0] = 1;
        return true;
    });

    RegisterImportHandler("VirtualAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t addr = 0, sz = 0, type = 0, prot = 0;
        if (!exec.Pop32(cpu, addr) || !exec.Pop32(cpu, sz) || !exec.Pop32(cpu, type) || !exec.Pop32(cpu, prot)) return false;
        (void)type; (void)prot;
        const uint32_t aligned_sz = (std::max(sz, 0x1000u) + 0xFFFu) & ~0xFFFu;
        const bool trace = std::getenv("MACKY_TRACE_VALLOC") != nullptr;
        if (trace) std::fprintf(stderr, "[valloc] addr=0x%08x size=0x%x type=0x%x ret=0x%08x\n", addr, sz, type, exec.ImportReturnAddress());
        if (exec.CurrentStep() >= TraceAllocFrom()) TraceAlloc(exec, cpu, "VirtualAlloc", addr, sz);
        if (addr != 0) {
            // Outside the main window (or an earlier region): commit it in the flat 4 GB space,
            // so the interpreter and lifted code (guest_mem + va) see the same zeroed pages.
            const uint32_t reg_base = addr & ~0xFFFu;
            const uint32_t reg_size = aligned_sz + 0x1000u;
            const uint64_t arena_lo = addr & ~uint64_t{0xFFFFu};
            const uint64_t arena_hi = (static_cast<uint64_t>(addr) + aligned_sz + 0xFFFFu) & ~uint64_t{0xFFFFu};
            if (!exec.IsGuestRangeMapped(addr, aligned_sz) && exec.InVallocArena(arena_lo, arena_hi)) {
                // Free VirtualAlloc address space beyond the main window: a reservation of its
                // own (MEM_COMMIT on a free range reserves it too), released by MEM_RELEASE.
                // Partly taken: Windows fails with ERROR_INVALID_ADDRESS.
                if (!exec.VirtualClaimArena(addr, aligned_sz)) {
                    SetLastError(487u);
                    cpu.regs[0] = 0u;
                    return true;
                }
            } else if (!exec.IsGuestRangeMapped(addr, aligned_sz) && aligned_sz <= 0x04000000u &&
                static_cast<uint64_t>(reg_base) + reg_size <= GuestMemory::kSpan && reg_base >= kNullGuardEnd) {
                if (!exec.memory_.Commit(reg_base, reg_size)) {
                    cpu.regs[0] = 0u;
                    return true;
                }
                exec.dynamic_regions_.push_back({reg_base, reg_size});
            } else {
                // Inside the main window: VirtualAlloc(NULL) must never hand this range out.
                exec.VirtualClaim(addr, aligned_sz, (type & 0x2000u) != 0);
            }
            cpu.regs[0] = addr;
        } else {
            // VirtualAlloc(NULL, ...): 64 KB-aligned, lowest free gap, released ranges reused.
            cpu.regs[0] = exec.VirtualReserve(aligned_sz);
            if (trace) std::fprintf(stderr, "[valloc]   -> 0x%08x\n", cpu.regs[0]);
            if (cpu.regs[0] == 0u) {
                SetLastError(8u); // ERROR_NOT_ENOUGH_MEMORY
                std::fprintf(stderr, "[x86 VirtualAlloc] out of guest address space: size=0x%x type=0x%x\n", sz, type);
                static int oom_dumps = 0;
                if (oom_dumps++ < 2) exec.PrintAddressSpaceStats();
            }
        }
        return true;
    });

    RegisterImportHandler("GetLastError", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = GetLastError();
        return true;
    });

    // ExitProcess(uExitCode): ends the whole run with that code from whichever thread calls it (before,
    // from a worker it ended only that thread and the process lived on). RunLoop turns the sentinel into
    // the run's result when process_exit_requested_ is set. Like Windows, no FLS callbacks run for the
    // threads that are cut short.
    RegisterImportHandler("ExitProcess", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t code = 0;
        if (!exec.Pop32(cpu, code)) return false;
        exec.process_exit_requested_ = true;
        exec.process_exit_code_ = code;
        cpu.regs[0] = code;
        cpu.eip = kReturnSentinel;
        return true;
    });

    RegisterImportHandler("IsBadReadPtr", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr = 0, ucb = 0;
        if (!exec.Pop32(cpu, ptr) || !exec.Pop32(cpu, ucb)) return false;
        if (ptr == 0) { cpu.regs[0] = 1; return true; }
        std::vector<uint8_t> tmp(std::min<uint32_t>(ucb, 64u));
        cpu.regs[0] = (ucb == 0 || exec.ReadGuestBytes(ptr, tmp.data(), tmp.size())) ? 0u : 1u;
        return true;
    });

    RegisterImportHandler("IsBadWritePtr", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr = 0, ucb = 0;
        if (!exec.Pop32(cpu, ptr) || !exec.Pop32(cpu, ucb)) return false;
        (void)ucb;
        cpu.regs[0] = (ptr == 0) ? 1u : 0u;
        return true;
    });

    RegisterImportHandler("VirtualFree", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t addr = 0, sz = 0, type = 0;
        if (!exec.Pop32(cpu, addr) || !exec.Pop32(cpu, sz) || !exec.Pop32(cpu, type)) return false;
        if (std::getenv("MACKY_TRACE_VALLOC"))
            std::fprintf(stderr, "[vfree] addr=0x%08x size=0x%x type=0x%x ret=0x%08x\n", addr, sz, type, exec.ImportReturnAddress());
        // MEM_DECOMMIT: Windows hands back zero-filled pages when the range is committed
        // again, and allocators that decommit free spans rely on it. Zero them now.
        if ((type & 0x4000u) != 0 && sz != 0) {
            const uint32_t start = addr & ~0xFFFu;
            const uint32_t end = (addr + sz + 0xFFFu) & ~0xFFFu;
            exec.FillGuest(start, 0, end - start);
        }
        // MEM_RELEASE of a VirtualAlloc reservation in the main window goes back to the free list;
        // one committed at an explicit address outside it is gone. Either way its pages read as
        // zero if allocated again.
        if ((type & 0x8000u) != 0) exec.DropMemoryModules(addr);
        if ((type & 0x8000u) != 0 && !exec.VirtualReleaseRegion(addr)) {
            bool found = false;
            for (size_t i = 0; i < exec.dynamic_regions_.size(); ++i) {
                if (exec.dynamic_regions_[i].base == (addr & ~0xFFFu)) { exec.ReleaseDynamicRegion(i); found = true; break; }
            }
            // A release we cannot match leaks the reservation's address space for good.
            static int misses = 0;
            if (!found && misses++ < 16)
                std::fprintf(stderr, "[x86 VirtualFree] MEM_RELEASE of unknown base 0x%08x (size=0x%x ret=0x%08x)\n", addr, sz,
                             exec.ImportReturnAddress());
        }
        cpu.regs[0] = 1;
        return true;
    });

    RegisterImportHandler("IsDebuggerPresent", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0;
        return true;
    });

    RegisterImportHandler("GetCurrentProcessId", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 1000u;
        return true;
    });

    RegisterImportHandler("GetCurrentThreadId", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        cpu.regs[0] = exec.CurrentThreadId();
        return true;
    });

    RegisterImportHandler("GetCurrentThread", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0xFFFFFFFEu; // pseudo-handle for current thread
        return true;
    });

    RegisterImportHandler("SetThreadPriority", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, prio = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, prio)) return false;
        (void)h; (void)prio;
        cpu.regs[0] = 1; // TRUE
        return true;
    });

    RegisterImportHandler("GetThreadPriority", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0;
        if (!exec.Pop32(cpu, h)) return false;
        (void)h;
        cpu.regs[0] = 0; // THREAD_PRIORITY_NORMAL
        return true;
    });

    RegisterImportHandler("GetPriorityClass", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0;
        if (!exec.Pop32(cpu, h)) return false;
        (void)h;
        cpu.regs[0] = 0x00000020u; // NORMAL_PRIORITY_CLASS
        return true;
    });

    RegisterImportHandler("SetPriorityClass", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, cls = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, cls)) return false;
        (void)h; (void)cls;
        cpu.regs[0] = 1; // TRUE
        return true;
    });

    RegisterImportHandler("NtSetInformationThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, cls = 0, info = 0, len = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, cls) || !exec.Pop32(cpu, info) || !exec.Pop32(cpu, len)) return false;
        (void)h; (void)cls; (void)info; (void)len;
        cpu.regs[0] = 0; // STATUS_SUCCESS
        return true;
    });

    RegisterImportHandler("NtQueryInformationThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, cls = 0, info = 0, len = 0, ret_len = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, cls) || !exec.Pop32(cpu, info) ||
            !exec.Pop32(cpu, len) || !exec.Pop32(cpu, ret_len)) return false;
        (void)h; (void)cls;
        if (info && len > 0 && len <= 4096) {
            std::vector<uint8_t> zeros(len, 0);
            exec.WriteGuestBytes(info, zeros.data(), len);
        }
        if (ret_len) exec.WriteGuestU32(ret_len, len);
        cpu.regs[0] = 0; // STATUS_SUCCESS
        return true;
    });

    RegisterImportHandler("NtQueryInformationProcess", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, cls = 0, info = 0, len = 0, ret_len = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, cls) || !exec.Pop32(cpu, info) ||
            !exec.Pop32(cpu, len) || !exec.Pop32(cpu, ret_len)) return false;
        (void)h; (void)cls;
        if (info && len > 0 && len <= 4096) {
            std::vector<uint8_t> zeros(len, 0);
            exec.WriteGuestBytes(info, zeros.data(), len);
        }
        if (ret_len) exec.WriteGuestU32(ret_len, len);
        cpu.regs[0] = 0; // STATUS_SUCCESS
        return true;
    });

    RegisterImportHandler("CheckRemoteDebuggerPresent", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, present_va = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, present_va)) return false;
        (void)h;
        if (present_va) exec.WriteGuestU32(present_va, 0u);
        cpu.regs[0] = 1; // TRUE
        return true;
    });

    RegisterImportHandler("GetTickCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        cpu.regs[0] = static_cast<uint32_t>(10000ull + exec.VirtualMicros() / 1000ull);
        return true;
    });

    RegisterImportHandler("Sleep", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ms = 0;
        if (!exec.Pop32(cpu, ms)) return false;
        // Only this thread sleeps; the clock jumps only if every thread is idle.
        exec.SleepCurrentThread(ms == 0xFFFFFFFFu ? UINT64_MAX : static_cast<uint64_t>(ms) * 1000ull);
        cpu.regs[0] = 0;
        return true;
    });

    // SleepEx lives in x86_shims_sync.cpp: alertable sleeps are waits that a user APC ends.

    RegisterImportHandler("OutputDebugStringA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr = 0;
        if (!exec.Pop32(cpu, ptr)) return false;
        if (ptr) {
            const std::string s = exec.ReadGuestCString(ptr);
            if (!s.empty()) std::fprintf(stderr, "[x86 DebugA] %s\n", s.c_str());
        }
        cpu.regs[0] = 0;
        return true;
    });

    RegisterImportHandler("OutputDebugStringW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr = 0;
        if (!exec.Pop32(cpu, ptr)) return false;
        if (ptr) {
            std::string s;
            for (uint32_t i = 0; i < 512; ++i) {
                uint16_t ch = 0;
                if (!exec.ReadGuestBytes(ptr + i * 2, &ch, 2) || ch == 0) break;
                s.push_back(static_cast<char>(ch < 128 ? ch : '?'));
            }
            if (!s.empty()) std::fprintf(stderr, "[x86 DebugW] %s\n", s.c_str());
        }
        cpu.regs[0] = 0;
        return true;
    });

    // Real date, moving with the virtual clock (see GuestWallClock).
    const auto wall = std::make_shared<GuestWallClock>(MakeGuestWallClock());
    RegisterImportHandler("GetSystemTimeAsFileTime", [wall](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ft_va = 0;
        if (!exec.Pop32(cpu, ft_va)) return false;
        const uint64_t ft = GuestFileTimeNow(*wall, exec);
        exec.WriteGuestU32(ft_va, static_cast<uint32_t>(ft));
        exec.WriteGuestU32(ft_va + 4, static_cast<uint32_t>(ft >> 32));
        cpu.regs[0] = 0;
        return true;
    });

    // Only the host's current UTC offset (Bias at +0), no daylight rules: TIME_ZONE_ID_UNKNOWN.
    // Keeps the CRT's localtime() (time() - bias) equal to GetLocalTime.
    RegisterImportHandler("GetTimeZoneInformation", [wall](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t tz_va = 0;
        if (!exec.Pop32(cpu, tz_va)) return false;
        if (tz_va) {
            std::vector<uint8_t> zeros(172, 0);
            exec.WriteGuestBytes(tz_va, zeros.data(), zeros.size());
            exec.WriteGuestU32(tz_va, static_cast<uint32_t>(wall->bias_min));
        }
        cpu.regs[0] = 0; // TIME_ZONE_ID_UNKNOWN
        return true;
    });

    RegisterImportHandler("GetLocalTime", [wall](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t st_va = 0;
        if (!exec.Pop32(cpu, st_va)) return false;
        if (st_va) {
            uint16_t st[8]{};
            const int64_t bias_ft = static_cast<int64_t>(wall->bias_min) * 600000000ll; // minutes -> 100 ns
            FileTimeToSystemTimeWords(static_cast<uint64_t>(static_cast<int64_t>(GuestFileTimeNow(*wall, exec)) - bias_ft), st);
            exec.WriteGuestBytes(st_va, st, sizeof(st));
        }
        cpu.regs[0] = 0;
        return true;
    });

    RegisterImportHandler("GetSystemTime", [wall](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t st_va = 0;
        if (!exec.Pop32(cpu, st_va)) return false;
        if (st_va) {
            uint16_t st[8]{};
            FileTimeToSystemTimeWords(GuestFileTimeNow(*wall, exec), st);
            exec.WriteGuestBytes(st_va, st, sizeof(st));
        }
        cpu.regs[0] = 0;
        return true;
    });

    RegisterImportHandler("QueryPerformanceCounter", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t li_va = 0;
        if (!exec.Pop32(cpu, li_va)) return false;
        const uint64_t counter = 1000000ull + exec.VirtualMicros() * 10ull; // 10 MHz (QueryPerformanceFrequency)
        exec.WriteGuestU32(li_va, static_cast<uint32_t>(counter & 0xFFFFFFFFu));
        exec.WriteGuestU32(li_va + 4, static_cast<uint32_t>(counter >> 32));
        cpu.regs[0] = 1;
        return true;
    });

    RegisterImportHandler("QueryPerformanceFrequency", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t li_va = 0;
        if (!exec.Pop32(cpu, li_va)) return false;
        exec.WriteGuestU32(li_va, 10000000u); // 10 MHz
        exec.WriteGuestU32(li_va + 4, 0u);
        cpu.regs[0] = 1;
        return true;
    });

    RegisterImportHandler("InitializeCriticalSection", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cs = 0; if (!exec.Pop32(cpu, cs)) return false; (void)cs; cpu.regs[0] = 0; return true;
    });
    RegisterImportHandler("InitializeCriticalSectionAndSpinCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cs = 0, spin = 0; if (!exec.Pop32(cpu, cs) || !exec.Pop32(cpu, spin)) return false; (void)cs; (void)spin; cpu.regs[0] = 1; return true;
    });
    RegisterImportHandler("InitializeCriticalSectionEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cs = 0, spin = 0, flags = 0;
        if (!exec.Pop32(cpu, cs) || !exec.Pop32(cpu, spin) || !exec.Pop32(cpu, flags)) return false;
        (void)cs; (void)spin; (void)flags; cpu.regs[0] = 1; return true;
    });
    RegisterImportHandler("OpenFileMappingA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t access, inherit, name_va;
        if (!exec.Pop32(cpu, access) || !exec.Pop32(cpu, inherit) || !exec.Pop32(cpu, name_va)) return false;
        (void)access; (void)inherit; (void)name_va; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("OpenFileMappingW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t access, inherit, name_va;
        if (!exec.Pop32(cpu, access) || !exec.Pop32(cpu, inherit) || !exec.Pop32(cpu, name_va)) return false;
        (void)access; (void)inherit; (void)name_va; cpu.regs[0] = 0u; return true;
    });
    // File mappings: a real object per CreateFileMapping (file contents copied into the guest
    // region on MapViewOfFile; a write view goes back to the file on FlushViewOfFile and
    // UnmapViewOfFile). Windows semantics for sizes, offsets (64 KB) and access.
    auto create_mapping = [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hf, sa, prot, hi, lo, name_va;
        if (!exec.Pop32(cpu, hf) || !exec.Pop32(cpu, sa) || !exec.Pop32(cpu, prot) ||
            !exec.Pop32(cpu, hi) || !exec.Pop32(cpu, lo) || !exec.Pop32(cpu, name_va)) return false;
        (void)sa; (void)name_va;
        HANDLE file = INVALID_HANDLE_VALUE;
        if (hf != 0xFFFFFFFFu) {
            file = LookupGuestHandle(hf);
            if (file == INVALID_HANDLE_VALUE) { SetLastError(6u); cpu.regs[0] = 0u; return true; }
        }
        HANDLE m = CreateFileMappingHost(file, prot & 0xFFu, (static_cast<uint64_t>(hi) << 32) | lo);
        cpu.regs[0] = m ? RegisterGuestHandle(m) : 0u;
        return true;
    };
    RegisterImportHandler("CreateFileMappingA", create_mapping);
    RegisterImportHandler("CreateFileMappingW", create_mapping);
    RegisterImportHandler("MapViewOfFile", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hm, access, off_hi, off_lo, bytes;
        if (!exec.Pop32(cpu, hm) || !exec.Pop32(cpu, access) || !exec.Pop32(cpu, off_hi) ||
            !exec.Pop32(cpu, off_lo) || !exec.Pop32(cpu, bytes)) return false;
        cpu.regs[0] = 0u;
        FileMappingInfo info;
        if (!QueryFileMapping(LookupGuestHandle(hm), &info)) { SetLastError(6u); return true; }
        const bool write = (access & FILE_MAP_WRITE) != 0;
        const bool copy = !write && (access & FILE_MAP_COPY) != 0;
        if ((write && info.protect != PAGE_READWRITE) || (copy && info.protect == PAGE_READONLY)) {
            SetLastError(5u); // ERROR_ACCESS_DENIED
            return true;
        }
        const uint64_t off = (static_cast<uint64_t>(off_hi) << 32) | off_lo;
        if ((off & 0xFFFFu) != 0) { SetLastError(1132u); return true; } // ERROR_MAPPED_ALIGNMENT
        if (off >= info.size) { SetLastError(87u); return true; }
        const uint64_t len = bytes ? bytes : info.size - off;
        if (off + len > info.size) { SetLastError(87u); return true; }
        if (len > 0x7FFFFFFFull) { SetLastError(8u); return true; }
        const uint32_t va = exec.VirtualReserve(static_cast<uint32_t>(len));
        if (!va) { SetLastError(8u); return true; }
        MappedView v;
        v.fd = DupFileMappingFd(LookupGuestHandle(hm));
        v.off = off; v.len = static_cast<uint32_t>(len); v.write = write;
        macky::devconsole::ScopedTimer map_timer(macky::devconsole::Timer::kFileMap, len);  // file.map.ms / file.map.mib: the whole copy
        if (v.fd >= 0) {
            std::vector<uint8_t> buf(std::min<uint64_t>(len, 4u << 20));
            for (uint64_t done = 0; done < len;) {
                const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), len - done));
                const ssize_t got = ::pread(v.fd, buf.data(), want, static_cast<off_t>(off + done));
                if (got <= 0) break; // past the file's end: the rest stays zero
                exec.WriteGuestBytes(va + static_cast<uint32_t>(done), buf.data(), static_cast<size_t>(got));
                done += static_cast<uint64_t>(got);
            }
        }
        { std::lock_guard<std::mutex> lock(g_views_mu); g_views[va] = v; }
        SetLastError(0u);
        cpu.regs[0] = va;
        return true;
    });
    RegisterImportHandler("FlushViewOfFile", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t addr, bytes;
        if (!exec.Pop32(cpu, addr) || !exec.Pop32(cpu, bytes)) return false;
        std::lock_guard<std::mutex> lock(g_views_mu);
        auto it = g_views.upper_bound(addr);
        if (it == g_views.begin()) { SetLastError(487u); cpu.regs[0] = 0u; return true; }
        --it;
        if (addr >= it->first + it->second.len) { SetLastError(487u); cpu.regs[0] = 0u; return true; }
        const uint32_t from = addr - it->first;
        const uint32_t n = bytes ? std::min(bytes, it->second.len - from) : it->second.len - from;
        cpu.regs[0] = FlushMappedView(exec, it->first, it->second, from, n) ? 1u : 0u;
        return true;
    });
    RegisterImportHandler("UnmapViewOfFile", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t addr; if (!exec.Pop32(cpu, addr)) return false;
        MappedView v;
        {
            std::lock_guard<std::mutex> lock(g_views_mu);
            auto it = g_views.find(addr);
            if (it == g_views.end()) { SetLastError(487u); cpu.regs[0] = 0u; return true; }
            v = it->second;
            g_views.erase(it);
        }
        const bool ok = FlushMappedView(exec, addr, v, 0, v.len);
        if (v.fd >= 0) ::close(v.fd);
        exec.VirtualReleaseRegion(addr);
        cpu.regs[0] = ok ? 1u : 0u;
        return true;
    });
    RegisterImportHandler("MessageBoxA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd, text_va, cap_va, type, ret_va = 0;
        exec.ReadGuestU32(cpu.regs[4], ret_va);  // caller, to tell the MessageBox sites apart in the log
        if (!exec.Pop32(cpu, hwnd) || !exec.Pop32(cpu, text_va) || !exec.Pop32(cpu, cap_va) || !exec.Pop32(cpu, type)) return false;
        (void)hwnd;
        const std::string text = AnsiToUtf8(text_va ? exec.ReadGuestCString(text_va) : "");
        const std::string cap = AnsiToUtf8(cap_va ? exec.ReadGuestCString(cap_va) : "");
        std::fprintf(stderr, "[x86 MessageBoxA] %s: %s (uType 0x%x, ret 0x%08x)\n", cap.c_str(), text.c_str(), type, ret_va);
        cpu.regs[0] = static_cast<uint32_t>(HostMessageBox(text, cap, type));
        return true;
    });
    RegisterImportHandler("MessageBoxW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hwnd, text_va, cap_va, type, ret_va = 0;
        exec.ReadGuestU32(cpu.regs[4], ret_va);  // caller, to tell the MessageBox sites apart in the log
        if (!exec.Pop32(cpu, hwnd) || !exec.Pop32(cpu, text_va) || !exec.Pop32(cpu, cap_va) || !exec.Pop32(cpu, type)) return false;
        (void)hwnd;
        auto read_w = [&](uint32_t va) {
            std::u16string w;
            for (uint32_t i = 0; va && i < 65536; ++i) {
                uint16_t ch = 0;
                if (!exec.ReadGuestBytes(va + i * 2, &ch, 2) || ch == 0) break;
                w.push_back(static_cast<char16_t>(ch));
            }
            return GuestUtf16ToUtf8(w);
        };
        const std::string text = read_w(text_va), cap = read_w(cap_va);
        std::fprintf(stderr, "[x86 MessageBoxW] %s: %s (uType 0x%x, ret 0x%08x)\n", cap.c_str(), text.c_str(), type, ret_va);
        cpu.regs[0] = static_cast<uint32_t>(HostMessageBox(text, cap, type));
        return true;
    });
    RegisterImportHandler("wsprintfA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        // __cdecl: do NOT pop arguments from ESP
        uint32_t out_va = 0, fmt_va = 0;
        if (!exec.ReadGuestU32(cpu.regs[4], out_va) || !exec.ReadGuestU32(cpu.regs[4] + 4, fmt_va)) return false;
        const std::string fmt = fmt_va ? exec.ReadGuestCString(fmt_va) : "";
        std::string out;
        uint32_t arg_idx = 2;
        for (size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] != '%' || i + 1 >= fmt.size()) {
                out.push_back(fmt[i]);
                continue;
            }
            ++i;
            if (fmt[i] == '%') { out.push_back('%'); continue; }
            bool zero_pad = false;
            int width = 0;
            if (fmt[i] == '0') { zero_pad = true; ++i; }
            while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt[i] - '0'); ++i; }
            if (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h')) ++i;
            if (i >= fmt.size()) break;
            uint32_t val = 0;
            exec.ReadGuestU32(cpu.regs[4] + arg_idx * 4, val);
            ++arg_idx;
            std::ostringstream part;
            if (fmt[i] == 's') {
                part << (val ? exec.ReadGuestCString(val) : "(null)");
            } else if (fmt[i] == 'd' || fmt[i] == 'i') {
                if (width > 0) part << std::setw(width) << std::setfill(zero_pad ? '0' : ' ');
                part << static_cast<int32_t>(val);
            } else if (fmt[i] == 'u') {
                if (width > 0) part << std::setw(width) << std::setfill(zero_pad ? '0' : ' ');
                part << val;
            } else if (fmt[i] == 'x' || fmt[i] == 'X' || fmt[i] == 'p') {
                if (width > 0) part << std::setw(width) << std::setfill(zero_pad ? '0' : ' ');
                if (fmt[i] == 'X') part << std::uppercase;
                part << std::hex << val;
            } else if (fmt[i] == 'c') {
                part << static_cast<char>(val & 0xFFu);
            } else {
                part << '%' << fmt[i];
            }
            out += part.str();
        }
        if (out_va) {
            exec.WriteGuestBytes(out_va, out.c_str(), out.size() + 1);
        }
        cpu.regs[0] = static_cast<uint32_t>(out.size());
        return true;
    });
    RegisterImportHandler("GetSystemInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t si_va = 0; if (!exec.Pop32(cpu, si_va)) return false;
        std::vector<uint8_t> zeros(36, 0);
        exec.WriteGuestBytes(si_va, zeros.data(), zeros.size());
        exec.WriteGuestU32(si_va + 4, 4096u); // dwPageSize
        exec.WriteGuestU32(si_va + 8, 0x00010000u); // lpMinimumApplicationAddress
        exec.WriteGuestU32(si_va + 12, 0x7FFEFFFFu); // lpMaximumApplicationAddress
        exec.WriteGuestU32(si_va + 20, 8u); // dwNumberOfProcessors
        cpu.regs[0] = 0;
        return true;
    });
    // Critical sections with real mutual exclusion. Guest threads are switched every few
    // thousand instructions at any point, so a no-op lock lets two threads run inside the
    // game's allocator at once and corrupts its heap. Layout (RTL_CRITICAL_SECTION):
    // +4 LockCount (-1 = free), +8 RecursionCount, +0xC OwningThread.
    struct CsState { uint32_t owner = 0; uint32_t recursion = 0; };
    auto cs_table = std::make_shared<std::unordered_map<uint32_t, CsState>>();
    auto cs_sync = [](X86HybridExecutor& exec, uint32_t cs, const CsState& st) {
        exec.WriteGuestU32(cs + 4u, st.owner ? 0u : 0xFFFFFFFFu);
        exec.WriteGuestU32(cs + 8u, st.recursion);
        exec.WriteGuestU32(cs + 0xCu, st.owner);
    };
    auto cs_try = [cs_table, cs_sync](X86HybridExecutor& exec, uint32_t cs) -> bool {
        CsState& st = (*cs_table)[cs];
        const uint32_t me = exec.CurrentThreadId();
        if (st.owner != 0 && st.owner != me) return false;
        st.owner = me;
        ++st.recursion;
        cs_sync(exec, cs, st);
        return true;
    };
    RegisterImportHandler("EnterCriticalSection", [cs_try](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cs = 0; if (!exec.Pop32(cpu, cs)) return false;
        if (!cs_try(exec, cs)) { exec.BlockAndRetryImport(); return true; }
        cpu.regs[0] = 0; return true;
    });
    RegisterImportHandler("TryEnterCriticalSection", [cs_try](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cs = 0; if (!exec.Pop32(cpu, cs)) return false;
        cpu.regs[0] = cs_try(exec, cs) ? 1u : 0u; return true;
    });
    RegisterImportHandler("LeaveCriticalSection", [cs_table, cs_sync](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cs = 0; if (!exec.Pop32(cpu, cs)) return false;
        auto it = cs_table->find(cs);
        if (it != cs_table->end() && it->second.owner == exec.CurrentThreadId() && it->second.recursion > 0) {
            if (--it->second.recursion == 0) it->second.owner = 0;
            cs_sync(exec, cs, it->second);
        }
        cpu.regs[0] = 0; return true;
    });
    RegisterImportHandler("DeleteCriticalSection", [cs_table](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cs = 0; if (!exec.Pop32(cpu, cs)) return false;
        cs_table->erase(cs);
        cpu.regs[0] = 0; return true;
    });

    // TLS slots live in the running thread's TEB (TEB.TlsSlots at +0xE10), as on Windows. TlsAlloc hands out
    // the lowest free index and TlsFree releases it; both zero the slot in every thread.
    RegisterImportHandler("TlsAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0;
        while (idx < 64u && (exec.tls_used_ >> idx & 1u)) ++idx;
        if (idx == 64u) { SetLastError(259u); cpu.regs[0] = 0xFFFFFFFFu; return true; } // ERROR_NO_MORE_ITEMS, TLS_OUT_OF_INDEXES
        exec.tls_used_ |= 1ull << idx;
        exec.ClearTlsSlotInAllThreads(idx);
        SetLastError(0u);
        cpu.regs[0] = idx;
        return true;
    });
    RegisterImportHandler("TlsFree", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0; if (!exec.Pop32(cpu, idx)) return false;
        if (idx >= 64u || !(exec.tls_used_ >> idx & 1u)) { SetLastError(87u); cpu.regs[0] = 0; return true; } // ERROR_INVALID_PARAMETER
        exec.tls_used_ &= ~(1ull << idx);
        exec.ClearTlsSlotInAllThreads(idx);
        SetLastError(0u);
        cpu.regs[0] = 1;
        return true;
    });
    RegisterImportHandler("TlsGetValue", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0; if (!exec.Pop32(cpu, idx)) return false;
        uint32_t v = 0;
        if (idx >= 64u) { SetLastError(87u); cpu.regs[0] = 0; return true; }
        exec.ReadGuestU32(0x7FFDE000u + 0xE10u + idx * 4u, v);
        SetLastError(0u); // TlsGetValue clears the error so callers can tell 0 from failure
        cpu.regs[0] = v;
        return true;
    });
    RegisterImportHandler("TlsSetValue", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0, val = 0; if (!exec.Pop32(cpu, idx) || !exec.Pop32(cpu, val)) return false;
        if (idx < 64u) { exec.WriteGuestU32(0x7FFDE000u + 0xE10u + idx * 4u, val); cpu.regs[0] = 1; }
        else { SetLastError(87u); cpu.regs[0] = 0; }
        return true;
    });

    RegisterImportHandler("EncodePointer", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; cpu.regs[0] = p; return true;
    });
    RegisterImportHandler("DecodePointer", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; cpu.regs[0] = p; return true;
    });

    RegisterImportHandler("GetCommandLineA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        static uint32_t cmd_va = 0;
        if (cmd_va == 0) {
            cmd_va = exec.GuestAlloc(64);
            const char cmd[] = "\"Sims2EP9.exe\"";
            exec.WriteGuestBytes(cmd_va, cmd, sizeof(cmd));
        }
        cpu.regs[0] = cmd_va;
        return true;
    });

    RegisterImportHandler("GetCommandLineW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        static uint32_t cmdw_va = 0;
        if (cmdw_va == 0) {
            cmdw_va = exec.GuestAlloc(64);
            const uint16_t cmd[] = {'S','i','m','s','2','E','P','9','.','e','x','e',0};
            exec.WriteGuestBytes(cmdw_va, cmd, sizeof(cmd));
        }
        cpu.regs[0] = cmdw_va;
        return true;
    });

    RegisterImportHandler("GetStartupInfoA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t si = 0; if (!exec.Pop32(cpu, si)) return false;
        std::vector<uint8_t> zeros(68, 0);
        exec.WriteGuestBytes(si, zeros.data(), zeros.size());
        exec.WriteGuestU32(si, 68u);
        cpu.regs[0] = 0;
        return true;
    });

    RegisterImportHandler("GetStartupInfoW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t si = 0; if (!exec.Pop32(cpu, si)) return false;
        std::vector<uint8_t> zeros(68, 0);
        exec.WriteGuestBytes(si, zeros.data(), zeros.size());
        exec.WriteGuestU32(si, 68u);
        cpu.regs[0] = 0;
        return true;
    });

    // Code pages of the guest language (SetGuestLcid; macky::locale_data): 1252 / 437 by default, as before.
    RegisterImportHandler("GetACP", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool { cpu.regs[0] = nls::AnsiCodePage(0u); return true; });
    RegisterImportHandler("GetOEMCP", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool { cpu.regs[0] = nls::OemCodePage(0u); return true; });
    RegisterImportHandler("IsValidCodePage", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cp = 0; if (!exec.Pop32(cpu, cp)) return false; (void)cp; cpu.regs[0] = 1; return true;
    });
    RegisterImportHandler("GetCPInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cp = 0, info = 0; if (!exec.Pop32(cpu, cp) || !exec.Pop32(cpu, info)) return false; (void)cp;
        if (info) {
            std::vector<uint8_t> zeros(20, 0);
            exec.WriteGuestBytes(info, zeros.data(), zeros.size());
            exec.WriteGuestU32(info, 1u); // MaxCharSize = 1
        }
        cpu.regs[0] = 1;
        return true;
    });
    RegisterImportHandler("GetStringTypeW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t info_type, src_va, cch, out_va;
        if (!exec.Pop32(cpu, info_type) || !exec.Pop32(cpu, src_va) || !exec.Pop32(cpu, cch) || !exec.Pop32(cpu, out_va)) return false;
        (void)info_type; (void)src_va;
        if (out_va && cch > 0 && cch < 4096) {
            std::vector<uint16_t> types(cch, 0x0100u); // C1_DEFINED
            exec.WriteGuestBytes(out_va, types.data(), types.size() * 2);
        }
        cpu.regs[0] = 1;
        return true;
    });
    RegisterImportHandler("LCMapStringW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t lcid, flags, src_va, cch_src, dst_va, cch_dst;
        if (!exec.Pop32(cpu, lcid) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, src_va) ||
            !exec.Pop32(cpu, cch_src) || !exec.Pop32(cpu, dst_va) || !exec.Pop32(cpu, cch_dst)) return false;
        (void)lcid; (void)flags;
        uint32_t n = (cch_src == 0xFFFFFFFFu) ? 1u : cch_src;
        if (dst_va && cch_dst >= n) {
            std::vector<uint16_t> buf(n, 0);
            exec.ReadGuestBytes(src_va, buf.data(), n * 2);
            exec.WriteGuestBytes(dst_va, buf.data(), n * 2);
        }
        cpu.regs[0] = n;
        return true;
    });
    RegisterImportHandler("AreFileApisANSI", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 1; // TRUE
        return true;
    });
    RegisterImportHandler("LCMapStringEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t locale_va, flags, src_va, cch_src, dst_va, cch_dst, ver_va, res_va, sort_h;
        if (!exec.Pop32(cpu, locale_va) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, src_va) ||
            !exec.Pop32(cpu, cch_src) || !exec.Pop32(cpu, dst_va) || !exec.Pop32(cpu, cch_dst) ||
            !exec.Pop32(cpu, ver_va) || !exec.Pop32(cpu, res_va) || !exec.Pop32(cpu, sort_h)) return false;
        (void)locale_va; (void)ver_va; (void)res_va; (void)sort_h;
        uint32_t n = cch_src;
        if (n == 0xFFFFFFFFu && src_va) {
            n = 0;
            while (n < 4096) {
                uint16_t ch = 0;
                if (!exec.ReadGuestBytes(src_va + n * 2, &ch, 2)) break;
                ++n;
                if (ch == 0) break;
            }
        }
        if (dst_va && cch_dst >= n && n > 0) {
            std::vector<uint16_t> buf(n, 0);
            exec.ReadGuestBytes(src_va, buf.data(), n * 2);
            if (flags & 0x00000100u) { // LCMAP_LOWERCASE
                for (auto& ch : buf) if (ch >= 'A' && ch <= 'Z') ch = static_cast<uint16_t>(ch - 'A' + 'a');
            } else if (flags & 0x00000200u) { // LCMAP_UPPERCASE
                for (auto& ch : buf) if (ch >= 'a' && ch <= 'z') ch = static_cast<uint16_t>(ch - 'a' + 'A');
            }
            exec.WriteGuestBytes(dst_va, buf.data(), n * 2);
        }
        cpu.regs[0] = n;
        return true;
    });
    RegisterImportHandler("HeapSize", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, flags = 0, p = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, p)) return false;
        (void)h; (void)flags;
        cpu.regs[0] = exec.HeapBlockSize(p); // (SIZE_T)-1 for a pointer the heap did not hand out
        return true;
    });
    RegisterImportHandler("HeapReAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, flags = 0, p = 0, sz = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, p) || !exec.Pop32(cpu, sz)) return false;
        (void)h;
        if (sz >= 0x10000u && exec.CurrentStep() >= TraceAllocFrom()) TraceAlloc(exec, cpu, "HeapReAlloc", p, sz);
        // HEAP_ZERO_MEMORY (0x08) zeroes the growth; HEAP_REALLOC_IN_PLACE_ONLY (0x10) never moves.
        cpu.regs[0] = exec.HeapReAllocBlock(p, sz, (flags & 0x10u) != 0, (flags & 0x08u) != 0);
        return true;
    });
    RegisterImportHandler("SetLastError", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t e = 0; if (!exec.Pop32(cpu, e)) return false; SetLastError(e); cpu.regs[0] = 0; return true;
    });
    RegisterImportHandler("TerminateProcess", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, code = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, code)) return false;
        (void)h; cpu.regs[0] = code; cpu.eip = kReturnSentinel; return true;
    });
    RegisterImportHandler("SetHandleCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t c = 0; if (!exec.Pop32(cpu, c)) return false; cpu.regs[0] = c; return true;
    });
    RegisterImportHandler("GetStdHandle", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t n = 0; if (!exec.Pop32(cpu, n)) return false; cpu.regs[0] = 0x10u + (n & 0xFu); return true;
    });
    // GetFileType: DISK for an open VFS file, CHAR for the standard-handle pseudo handles (GetStdHandle gives
    // 0x10..0x1F), PIPE for the named-pipe handle, UNKNOWN + ERROR_INVALID_HANDLE for everything else
    // (invalid, closed, mapping objects, events, threads). It was CHAR for all of them, which made STLport
    // think no file is regular (no mapping, size 0) and the CRT flag every file as a device.
    RegisterImportHandler("GetFileType", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        DWORD type = 0; // FILE_TYPE_UNKNOWN
        if (h >= 0x10u && h < 0x20u) type = 2u;                           // FILE_TYPE_CHAR
        else if (h == 0x310u) type = 3u;                                   // FILE_TYPE_PIPE (CreateNamedPipe)
        else if (h != 0u && h != 0xFFFFFFFFu) type = GetFileTypeHost(LookupGuestHandle(h)); // FILE_TYPE_DISK
        SetLastError(type ? 0u : 6u); // NO_ERROR / ERROR_INVALID_HANDLE
        cpu.regs[0] = type;
        return true;
    });
    // The Windows the x86 guest runs on: DefaultWindowsOsVersion (6.1.7601), the same source the registry and DxDiag read.
    RegisterImportHandler("GetVersion", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        const WindowsOsVersion os = DefaultWindowsOsVersion(WindowsGuestArch::X86);
        cpu.regs[0] = (os.build << 16) | ((os.minor & 0xFFu) << 8) | (os.major & 0xFFu);
        return true;
    });
    RegisterImportHandler("GetVersionExA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr_va = 0;
        if (!exec.Pop32(cpu, ptr_va)) return false;
        if (ptr_va) {
            uint32_t sz = 0;
            exec.ReadGuestU32(ptr_va, sz);
            if (sz >= 20 && sz <= 512) {
                std::vector<uint8_t> zeros(sz - 4, 0);
                exec.WriteGuestBytes(ptr_va + 4, zeros.data(), zeros.size());
            }
            const WindowsOsVersion os = DefaultWindowsOsVersion(WindowsGuestArch::X86);
            exec.WriteGuestU32(ptr_va + 4, os.major);
            exec.WriteGuestU32(ptr_va + 8, os.minor);
            exec.WriteGuestU32(ptr_va + 12, os.build);
            exec.WriteGuestU32(ptr_va + 16, 2u);   // VER_PLATFORM_WIN32_NT
        }
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("GetVersionExW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr_va = 0;
        if (!exec.Pop32(cpu, ptr_va)) return false;
        if (ptr_va) {
            uint32_t sz = 0;
            exec.ReadGuestU32(ptr_va, sz);
            if (sz >= 20 && sz <= 512) {
                std::vector<uint8_t> zeros(sz - 4, 0);
                exec.WriteGuestBytes(ptr_va + 4, zeros.data(), zeros.size());
            }
            const WindowsOsVersion os = DefaultWindowsOsVersion(WindowsGuestArch::X86);
            exec.WriteGuestU32(ptr_va + 4, os.major);
            exec.WriteGuestU32(ptr_va + 8, os.minor);
            exec.WriteGuestU32(ptr_va + 12, os.build);
            exec.WriteGuestU32(ptr_va + 16, 2u);   // VER_PLATFORM_WIN32_NT
        }
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("HeapCreate", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0, c = 0; if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c)) return false;
        (void)a; (void)b; (void)c; cpu.regs[0] = 0x7D000000u; return true;
    });
    RegisterImportHandler("HeapDestroy", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1; return true;
    });
    RegisterImportHandler("SetUnhandledExceptionFilter", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t f = 0; if (!exec.Pop32(cpu, f)) return false; (void)f; cpu.regs[0] = 0; return true;
    });

    RegisterImportHandler("IsProcessorFeaturePresent", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t feat = 0;
        if (!exec.Pop32(cpu, feat)) return false;
        // PF_XMMI_INSTRUCTIONS_AVAILABLE (6), PF_XMMI64_INSTRUCTIONS_AVAILABLE (10), PF_FASTFAIL_AVAILABLE (23)
        cpu.regs[0] = (feat == 6 || feat == 10 || feat == 23) ? 1u : 0u;
        return true;
    });

    // Fiber-local storage, per thread: the slot table (index -> callback) is process-wide, the values live in
    // an array of kFlsSlots dwords that TEB.FlsData points to (allocated by the thread's first FlsSetValue). The
    // static CRT keeps its _tiddata (errno, strtok, locale, exception in flight) here, so a shared value
    // would hand every thread the same one. FlsGetValue / FlsSetValue only read and write guest memory and
    // stay leaf imports (IsLeafImport); the callbacks run from FlsFree and when a thread ends.
    RegisterImportHandler("FlsAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cb = 0; if (!exec.Pop32(cpu, cb)) return false;
        uint32_t idx = 0;
        while (idx < kFlsSlots && exec.fls_.used[idx]) ++idx;
        if (idx == kFlsSlots) { SetLastError(8u); cpu.regs[0] = 0xFFFFFFFFu; return true; } // ERROR_NOT_ENOUGH_MEMORY, FLS_OUT_OF_INDEXES
        exec.fls_.used[idx] = true;
        exec.fls_.callback[idx] = cb;
        exec.ClearFlsSlotInAllThreads(idx);
        SetLastError(0u);
        cpu.regs[0] = idx;
        return true;
    });
    RegisterImportHandler("FlsFree", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0; if (!exec.Pop32(cpu, idx)) return false;
        if (idx >= kFlsSlots || !exec.fls_.used[idx]) { SetLastError(87u); cpu.regs[0] = 0; return true; } // ERROR_INVALID_PARAMETER
        // The callback sees the value of every thread that stored one (Windows runs it for each fiber).
        auto run = std::make_shared<FlsCallbackRun>();
        const uint32_t cb = exec.fls_.callback[idx];
        for (size_t t = 0; t < exec.threads_.size(); ++t) {
            const uint8_t* teb = exec.ThreadTebBytes(t);
            if (!teb) continue;
            uint32_t arr = 0, v = 0;
            std::memcpy(&arr, teb + kTebFlsData, 4);
            if (!arr || !exec.ReadGuestU32(arr + idx * 4u, v) || v == 0) continue;
            exec.WriteGuestU32(arr + idx * 4u, 0u);
            if (cb) run->items.emplace_back(cb, v);
        }
        exec.fls_.used[idx] = false;
        exec.fls_.callback[idx] = 0;
        SetLastError(0u);
        cpu.regs[0] = 1;
        if (!run->items.empty()) {
            run->last = [](HybridCpuState& c, X86HybridExecutor&) { c.regs[0] = 1; };
            StepFlsCallbackRun(run, cpu, exec);
        }
        return true;
    });
    RegisterImportHandler("FlsGetValue", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0; if (!exec.Pop32(cpu, idx)) return false;
        if (idx >= kFlsSlots || !exec.fls_.used[idx]) { SetLastError(87u); cpu.regs[0] = 0; return true; } // ERROR_INVALID_PARAMETER
        uint32_t arr = 0, v = 0;
        exec.ReadGuestU32(kTebBase + kTebFlsData, arr);
        if (arr) exec.ReadGuestU32(arr + idx * 4u, v);
        SetLastError(0u); // success clears the error, as the docs say
        cpu.regs[0] = v;
        return true;
    });
    RegisterImportHandler("FlsSetValue", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t idx = 0, val = 0; if (!exec.Pop32(cpu, idx) || !exec.Pop32(cpu, val)) return false;
        if (idx >= kFlsSlots || !exec.fls_.used[idx]) { SetLastError(87u); cpu.regs[0] = 0; return true; }
        uint32_t arr = 0;
        exec.ReadGuestU32(kTebBase + kTebFlsData, arr);
        if (!arr) {
            arr = exec.GuestAlloc(kFlsSlots * 4u);
            if (!arr) { SetLastError(8u); cpu.regs[0] = 0; return true; } // ERROR_NOT_ENOUGH_MEMORY
            const std::vector<uint8_t> zeros(kFlsSlots * 4u, 0);
            exec.WriteGuestBytes(arr, zeros.data(), zeros.size());
            exec.WriteGuestU32(kTebBase + kTebFlsData, arr);
        }
        exec.WriteGuestU32(arr + idx * 4u, val);
        SetLastError(0u);
        cpu.regs[0] = 1;
        return true;
    });

    RegisterImportHandler("GetCurrentProcess", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0xFFFFFFFFu;
        return true;
    });

    RegisterImportHandler("InitializeSListHead", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t list_head = 0; if (!exec.Pop32(cpu, list_head)) return false;
        exec.WriteGuestU32(list_head, 0);
        exec.WriteGuestU32(list_head + 4, 0);
        cpu.regs[0] = 0;
        return true;
    });

    // lstr* family (KERNEL32). Comparisons are ordinal/ASCII-case-folded, which matches
    // CompareString for the file names, keys and identifiers games pass here.
    {
        auto read_w = [](X86HybridExecutor& e, uint32_t va, size_t max = 32768) {
            std::u16string out;
            for (size_t i = 0; va && i < max; ++i) {
                uint16_t ch = 0;
                if (!e.ReadGuestBytes(va + static_cast<uint32_t>(i * 2), &ch, 2) || ch == 0) break;
                out.push_back(static_cast<char16_t>(ch));
            }
            return out;
        };
        auto read_a = [](X86HybridExecutor& e, uint32_t va) { return va ? e.ReadGuestCString(va, 32768) : std::string(); };
        auto fold = [](uint32_t c) -> uint32_t { return (c >= 'a' && c <= 'z') ? c - 32u : c; };
        auto cmp = [fold](const auto& a, const auto& b, bool ci) -> uint32_t {
            const size_t n = std::min(a.size(), b.size());
            for (size_t i = 0; i < n; ++i) {
                uint32_t x = static_cast<uint32_t>(a[i]) & (sizeof(a[0]) == 1 ? 0xFFu : 0xFFFFu);
                uint32_t y = static_cast<uint32_t>(b[i]) & (sizeof(b[0]) == 1 ? 0xFFu : 0xFFFFu);
                if (ci) { x = fold(x); y = fold(y); }
                if (x != y) return x < y ? 0xFFFFFFFFu : 1u;
            }
            if (a.size() == b.size()) return 0u;
            return a.size() < b.size() ? 0xFFFFFFFFu : 1u;
        };
        auto two_args = [](HybridCpuState& cpu, X86HybridExecutor& e, uint32_t& a, uint32_t& b) {
            return e.Pop32(cpu, a) && e.Pop32(cpu, b);
        };
        RegisterImportHandler("lstrcmpA", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a = 0, b = 0; if (!two_args(cpu, e, a, b)) return false;
            cpu.regs[0] = cmp(read_a(e, a), read_a(e, b), false); return true;
        });
        RegisterImportHandler("lstrcmpiA", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a = 0, b = 0; if (!two_args(cpu, e, a, b)) return false;
            cpu.regs[0] = cmp(read_a(e, a), read_a(e, b), true); return true;
        });
        RegisterImportHandler("lstrcmpW", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a = 0, b = 0; if (!two_args(cpu, e, a, b)) return false;
            cpu.regs[0] = cmp(read_w(e, a), read_w(e, b), false); return true;
        });
        RegisterImportHandler("lstrcmpiW", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a = 0, b = 0; if (!two_args(cpu, e, a, b)) return false;
            cpu.regs[0] = cmp(read_w(e, a), read_w(e, b), true); return true;
        });
        RegisterImportHandler("lstrlenA", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a = 0; if (!e.Pop32(cpu, a)) return false;
            cpu.regs[0] = static_cast<uint32_t>(read_a(e, a).size()); return true;
        });
        RegisterImportHandler("lstrlenW", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a = 0; if (!e.Pop32(cpu, a)) return false;
            cpu.regs[0] = static_cast<uint32_t>(read_w(e, a).size()); return true;
        });
        RegisterImportHandler("lstrcpyA", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t d = 0, src = 0; if (!two_args(cpu, e, d, src)) return false;
            const std::string v = read_a(e, src);
            e.WriteGuestBytes(d, v.c_str(), v.size() + 1); cpu.regs[0] = d; return true;
        });
        RegisterImportHandler("lstrcpyW", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t d = 0, src = 0; if (!two_args(cpu, e, d, src)) return false;
            const std::u16string v = read_w(e, src);
            e.WriteGuestBytes(d, v.c_str(), (v.size() + 1) * 2); cpu.regs[0] = d; return true;
        });
        RegisterImportHandler("lstrcatA", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t d = 0, src = 0; if (!two_args(cpu, e, d, src)) return false;
            const std::string v = read_a(e, d) + read_a(e, src);
            e.WriteGuestBytes(d, v.c_str(), v.size() + 1); cpu.regs[0] = d; return true;
        });
        RegisterImportHandler("lstrcatW", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t d = 0, src = 0; if (!two_args(cpu, e, d, src)) return false;
            const std::u16string v = read_w(e, d) + read_w(e, src);
            e.WriteGuestBytes(d, v.c_str(), (v.size() + 1) * 2); cpu.regs[0] = d; return true;
        });
        // lstrcpyn copies at most n-1 characters and always terminates (when n > 0).
        RegisterImportHandler("lstrcpynA", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t d = 0, src = 0, n = 0; if (!two_args(cpu, e, d, src) || !e.Pop32(cpu, n)) return false;
            if (n > 0) { std::string v = read_a(e, src); if (v.size() > n - 1) v.resize(n - 1); e.WriteGuestBytes(d, v.c_str(), v.size() + 1); }
            cpu.regs[0] = d; return true;
        });
        RegisterImportHandler("lstrcpynW", [=](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t d = 0, src = 0, n = 0; if (!two_args(cpu, e, d, src) || !e.Pop32(cpu, n)) return false;
            if (n > 0) { std::u16string v = read_w(e, src); if (v.size() > n - 1) v.resize(n - 1); e.WriteGuestBytes(d, v.c_str(), (v.size() + 1) * 2); }
            cpu.regs[0] = d; return true;
        });
    }

    RegisterImportHandler("GetEnvironmentStringsW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        static uint32_t env_va = 0;
        if (env_va == 0) {
            env_va = exec.GuestAlloc(64);
            const uint16_t env[] = {'P','A','T','H','=','C',':','\\',0,0};
            exec.WriteGuestBytes(env_va, env, sizeof(env));
        }
        cpu.regs[0] = env_va;
        return true;
    });

    RegisterImportHandler("FreeEnvironmentStringsW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 1; return true;
    });

    RegisterImportHandler("WideCharToMultiByte", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cp, flags, wide_va, cch_wide, mb_va, cb_mb, def_ch, used_def;
        if (!exec.Pop32(cpu, cp) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, wide_va) ||
            !exec.Pop32(cpu, cch_wide) || !exec.Pop32(cpu, mb_va) || !exec.Pop32(cpu, cb_mb) ||
            !exec.Pop32(cpu, def_ch) || !exec.Pop32(cpu, used_def)) return false;
        (void)flags;
        // CP_ACP (0), CP_THREAD_ACP (3) and 1252 are the guest ANSI page: real cp1252, with the default
        // character ('?' or *lpDefaultChar) and *lpUsedDefaultChar for what the page cannot hold.
        const bool cp1252 = cp == 0u || cp == 3u || cp == 1252u;
        uint8_t def_b = '?';
        if (cp1252 && def_ch) { uint8_t d = 0; if (exec.ReadGuestBytes(def_ch, &d, 1) && d) def_b = d; }
        bool used_default = false;
        uint32_t count = 0;
        while (cch_wide == 0xFFFFFFFFu || count < cch_wide) {
            uint16_t ch = 0;
            if (!exec.ReadGuestBytes(wide_va + count * 2, &ch, 2)) break;
            if (mb_va != 0 && count < cb_mb) {
                uint8_t b = static_cast<uint8_t>(ch & 0xFFu);
                if (cp1252 && !win32kbd::Utf16ToCp1252(ch, b)) { b = def_b; used_default = true; }
                exec.WriteGuestBytes(mb_va + count, &b, 1);
            }
            ++count;
            if (cch_wide == 0xFFFFFFFFu && ch == 0) break;
        }
        if (used_def) exec.WriteGuestU32(used_def, used_default ? 1u : 0u);
        cpu.regs[0] = count;
        return true;
    });

    RegisterImportHandler("MultiByteToWideChar", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cp, flags, mb_va, cb_mb, wide_va, cch_wide;
        if (!exec.Pop32(cpu, cp) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, mb_va) ||
            !exec.Pop32(cpu, cb_mb) || !exec.Pop32(cpu, wide_va) || !exec.Pop32(cpu, cch_wide)) return false;
        (void)flags;
        const bool cp1252 = cp == 0u || cp == 3u || cp == 1252u; // guest ANSI page
        uint32_t count = 0;
        while (cb_mb == 0xFFFFFFFFu || count < cb_mb) {
            uint8_t b = 0;
            if (!exec.ReadGuestBytes(mb_va + count, &b, 1)) break;
            if (wide_va != 0 && count < cch_wide) {
                uint16_t w = cp1252 ? win32kbd::Cp1252ToUtf16(b) : b;
                exec.WriteGuestBytes(wide_va + count * 2, &w, 2);
            }
            ++count;
            if (cb_mb == 0xFFFFFFFFu && b == 0) break;
        }
        cpu.regs[0] = count;
        return true;
    });

    // CRT heap functions (cdecl: caller cleans stack, do NOT Pop32 arguments)
    RegisterImportHandler("malloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sz = 0;
        if (!exec.ReadGuestU32(cpu.regs[4], sz)) return false;
        cpu.regs[0] = exec.HeapAllocBlock(sz, false);
        return true;
    });

    RegisterImportHandler("calloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t nmemb = 0, sz = 0;
        if (!exec.ReadGuestU32(cpu.regs[4], nmemb) || !exec.ReadGuestU32(cpu.regs[4] + 4, sz)) return false;
        const uint64_t total = static_cast<uint64_t>(nmemb) * static_cast<uint64_t>(sz);
        cpu.regs[0] = (total <= 0x7FFFFFFFull) ? exec.HeapAllocBlock(static_cast<uint32_t>(total), true) : 0u;
        return true;
    });

    RegisterImportHandler("realloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t old_ptr = 0, new_sz = 0;
        if (!exec.ReadGuestU32(cpu.regs[4], old_ptr) || !exec.ReadGuestU32(cpu.regs[4] + 4, new_sz)) return false;
        if (old_ptr && new_sz == 0) { exec.HeapFreeBlock(old_ptr); cpu.regs[0] = 0u; return true; }
        cpu.regs[0] = exec.HeapReAllocBlock(old_ptr, new_sz, false, false);
        return true;
    });

    RegisterImportHandler("free", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0;
        if (!exec.ReadGuestU32(cpu.regs[4], p)) return false; // cdecl: argument stays on the stack
        if (p) exec.HeapFreeBlock(p);
        cpu.regs[0] = 0;
        return true;
    });

    RegisterImportHandler("GetProcessHeap", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0x7D000000u;
        return true;
    });

    RegisterImportHandler("HeapAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t heap = 0, flags = 0, sz = 0;
        if (!exec.Pop32(cpu, heap) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, sz)) return false;
        (void)heap;
        if (sz >= 0x10000u && exec.CurrentStep() >= TraceAllocFrom()) TraceAlloc(exec, cpu, "HeapAlloc", heap, sz);
        cpu.regs[0] = exec.HeapAllocBlock(sz, (flags & 0x08u) != 0); // HEAP_ZERO_MEMORY
        return true;
    });

    RegisterImportHandler("HeapFree", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t heap = 0, flags = 0, ptr = 0;
        if (!exec.Pop32(cpu, heap) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, ptr)) return false;
        (void)heap; (void)flags;
        if (ptr) exec.HeapFreeBlock(ptr);
        cpu.regs[0] = 1;
        return true;
    });

    // Shared by ReadFile / ReadFileEx on a FILE_FLAG_OVERLAPPED handle: reads at the OVERLAPPED's
    // Offset, fills Internal / InternalHigh and (when asked) leaves hEvent signaled, as the Windows
    // I/O manager does when the request completes inline. Never reports ERROR_IO_PENDING: every read
    // here finishes before the call returns, which Windows also allows (ReadFile then returns TRUE).
    // Returns the ReadFile result; `*br` is the bytes read. `signal_event`: ReadFile only (ReadFileEx
    // ignores hEvent).
    auto overlapped_read = [](X86HybridExecutor& exec, HANDLE host, uint32_t buf_va, uint32_t n,
                              uint32_t ov_va, bool signal_event, DWORD* br) -> BOOL {
        uint32_t lo = 0, hi = 0, hevent = 0;
        exec.ReadGuestU32(ov_va + 8, lo);
        exec.ReadGuestU32(ov_va + 12, hi);
        exec.ReadGuestU32(ov_va + 16, hevent);
        const uint64_t off = (static_cast<uint64_t>(hi) << 32) | lo;
        // Windows clears the event (and sets Internal = STATUS_PENDING) when the request starts. With
        // hEvent == 0 it signals the file handle itself, which Ready() already treats as signaled.
        // Bit 0 of hEvent suppresses completion-port packets; it is not part of the handle.
        const uint32_t ev = hevent & ~1u;
        if (signal_event && ev) ResetGuestEvent(exec, ev);
        exec.WriteGuestU32(ov_va, 0x103u); // STATUS_PENDING
        uint8_t* span = n ? exec.GuestSpan(buf_va, n) : nullptr;
        std::vector<uint8_t> tmp;
        void* dst = span;
        if (!span && n) { tmp.resize(n); dst = tmp.data(); }
        BOOL ok = ReadFileAt(host, dst, n, br, off);
        if (ok && *br == 0 && n != 0) { // overlapped read at/after the end fails with ERROR_HANDLE_EOF
            SetLastError(38u);
            ok = 0;
        }
        if (*br > 0 && !span) exec.WriteGuestBytes(buf_va, tmp.data(), *br);
        exec.WriteGuestU32(ov_va, ok ? 0u : 0xC0000011u); // Internal: STATUS_SUCCESS / STATUS_END_OF_FILE
        exec.WriteGuestU32(ov_va + 4, *br);                // InternalHigh: bytes transferred
        if (signal_event && ev) SignalGuestEvent(exec, ev);
        return ok;
    };

    RegisterImportHandler("ReadFile", [overlapped_read](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a0, a1, a2, a3, a4;
        if (!exec.Pop32(cpu, a0) || !exec.Pop32(cpu, a1) || !exec.Pop32(cpu, a2) ||
            !exec.Pop32(cpu, a3) || !exec.Pop32(cpu, a4)) {
            return false;
        }
        // Outer timer covers the guest-side bookkeeping too; the VFS ReadFile has its own (same
        // kind, nested: counted once) that also reports the bytes.
        macky::devconsole::ScopedTimer read_timer(macky::devconsole::Timer::kFileRead);
        const HANDLE host = LookupGuestHandle(a0);
        // OVERLAPPED (32-bit layout: Internal, InternalHigh, Offset, OffsetHigh, hEvent): honoured
        // only on a handle opened with FILE_FLAG_OVERLAPPED, as Windows does; on a synchronous one
        // the pointer is ignored, as before. The read completes inline (no pending I/O).
        const bool use_ov = a4 != 0 && macky::IsOverlappedHandle(host);
        DWORD br = 0;
        BOOL ok;
        if (use_ov) {
            ok = overlapped_read(exec, host, a1, a2, a4, true, &br);
        } else {
            // Straight into guest memory when the range is valid (no bounce buffer); otherwise the old
            // path, which fails the write like WriteGuestBytes does.
            uint8_t* span = a2 ? exec.GuestSpan(a1, a2) : nullptr;
            std::vector<uint8_t> tmp;
            void* dst = span;
            if (!span && a2) { tmp.resize(a2); dst = tmp.data(); }
            ok = ReadFile(host, dst, a2, &br, nullptr);
            if (br > 0 && !span) exec.WriteGuestBytes(a1, tmp.data(), br);
        }
        if (TraceFiles()) {
            uint32_t ov_lo = 0, ov_hi = 0;
            if (a4) { exec.ReadGuestU32(a4 + 8, ov_lo); exec.ReadGuestU32(a4 + 12, ov_hi); }
            std::fprintf(stderr, "[file] ReadFile h=0x%08x buf=0x%08x want=%u got=%u ov=0x%08x off=%u\n", a0, a1, a2, br, a4, ov_lo);
        }
        if (a3) {
            exec.WriteGuestU32(a3, br);
        }
        cpu.regs[0] = static_cast<uint32_t>(ok);
        return true;
    });

    // GetOverlappedResult(hFile, lpOverlapped, lpNumberOfBytesTransferred, bWait): reads back what
    // ReadFile left in the guest OVERLAPPED. Reads complete inline, so a request is only still
    // STATUS_PENDING if the guest built the OVERLAPPED itself; bWait cannot make it finish.
    RegisterImportHandler("GetOverlappedResult", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t file = 0, ov = 0, nbytes = 0, wait = 0;
        if (!exec.Pop32(cpu, file) || !exec.Pop32(cpu, ov) || !exec.Pop32(cpu, nbytes) || !exec.Pop32(cpu, wait)) return false;
        (void)file; (void)wait;
        uint32_t internal = 0, high = 0;
        if (!ov || !exec.ReadGuestU32(ov, internal) || !exec.ReadGuestU32(ov + 4, high)) {
            SetLastError(87u); // ERROR_INVALID_PARAMETER
            cpu.regs[0] = 0u;
            return true;
        }
        if (internal == 0x103u) { // STATUS_PENDING
            SetLastError(996u);   // ERROR_IO_INCOMPLETE
            cpu.regs[0] = 0u;
            return true;
        }
        if (nbytes) exec.WriteGuestU32(nbytes, high);
        if (internal == 0u) {
            cpu.regs[0] = 1u;
        } else {
            SetLastError(internal == 0xC0000011u ? 38u /* ERROR_HANDLE_EOF */ : 31u /* ERROR_GEN_FAILURE */);
            cpu.regs[0] = 0u;
        }
        return true;
    });

    // ReadFileEx(hFile, lpBuffer, nNumberOfBytesToRead, lpOverlapped, lpCompletionRoutine): the read
    // happens now; the routine is a user APC (dwErrorCode, dwNumberOfBytesTransfered, lpOverlapped)
    // that runs in this thread's next alertable wait (SleepEx / Wait*Ex with bAlertable).
    RegisterImportHandler("ReadFileEx", [overlapped_read](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t file = 0, buf = 0, n = 0, ov = 0, routine = 0;
        if (!exec.Pop32(cpu, file) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, n) ||
            !exec.Pop32(cpu, ov) || !exec.Pop32(cpu, routine)) {
            return false;
        }
        const HANDLE host = LookupGuestHandle(file);
        if (!ov || !routine || !macky::IsOverlappedHandle(host)) { // Windows needs FILE_FLAG_OVERLAPPED
            SetLastError(87u); // ERROR_INVALID_PARAMETER
            cpu.regs[0] = 0u;
            return true;
        }
        DWORD br = 0;
        const BOOL ok = overlapped_read(exec, host, buf, n, ov, false, &br);
        const uint32_t err = ok ? 0u : 38u; // ERROR_HANDLE_EOF
        exec.QueueGuestApc(0xFFFFFFFEu, routine, std::vector<uint32_t>{err, br, ov});
        cpu.regs[0] = 1u;
        return true;
    });

    RegisterImportHandler("CloseHandle", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a0;
        if (!exec.Pop32(cpu, a0)) return false;
        if (CloseGuestHandle(a0)) {
            cpu.regs[0] = 1u;
            return true;
        }
        const bool is_synth = IsSyncHandle(a0) ||
                              (a0 >= 0x10u && a0 <= 0x1Fu) ||
                              (a0 >= 0x200u && a0 <= 0x3FFu) ||
                              (a0 >= 0x5000u && a0 <= 0x5FFFu) ||
                              a0 == 0xFFFFFFFEu;
        if (is_synth) {
            cpu.regs[0] = 1u;
            return true;
        }
        SetLastError(6u); // ERROR_INVALID_HANDLE
        cpu.regs[0] = 0u;
        return true;
    });

    RegisterImportHandler("GlobalMemoryStatus", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr_va;
        if (!exec.Pop32(cpu, ptr_va)) return false;
        MEMORYSTATUS ms{};
        GlobalMemoryStatus(&ms);
        exec.WriteGuestBytes(ptr_va, &ms, sizeof(ms));
        cpu.regs[0] = 0;
        return true;
    });

    RegisterImportHandler("GetTempPathA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t len = 0, buf_va = 0;
        if (!exec.Pop32(cpu, len) || !exec.Pop32(cpu, buf_va)) return false;
        const char kTemp[] = "C:\\Temp\\";
        if (buf_va && len >= sizeof(kTemp)) {
            exec.WriteGuestBytes(buf_va, kTemp, sizeof(kTemp));
        }
        cpu.regs[0] = 8u;
        return true;
    });

    RegisterImportHandler("GetTempPathW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t len = 0, buf_va = 0;
        if (!exec.Pop32(cpu, len) || !exec.Pop32(cpu, buf_va)) return false;
        const uint16_t kTempW[] = {'C', ':', '\\', 'T', 'e', 'm', 'p', '\\', 0};
        if (buf_va && len >= 9u) {
            exec.WriteGuestBytes(buf_va, kTempW, sizeof(kTempW));
        }
        cpu.regs[0] = 8u;
        return true;
    });

    RegisterImportHandler("GetTempFileNameA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dir_va = 0, prefix_va = 0, uniq = 0, out_va = 0;
        if (!exec.Pop32(cpu, dir_va) || !exec.Pop32(cpu, prefix_va) || !exec.Pop32(cpu, uniq) || !exec.Pop32(cpu, out_va)) return false;
        (void)dir_va; (void)prefix_va;
        const char kName[] = "C:\\Temp\\tmp1.tmp";
        if (out_va) exec.WriteGuestBytes(out_va, kName, sizeof(kName));
        cpu.regs[0] = uniq ? uniq : 1u;
        return true;
    });

    RegisterImportHandler("GetTempFileNameW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dir_va = 0, prefix_va = 0, uniq = 0, out_va = 0;
        if (!exec.Pop32(cpu, dir_va) || !exec.Pop32(cpu, prefix_va) || !exec.Pop32(cpu, uniq) || !exec.Pop32(cpu, out_va)) return false;
        (void)dir_va; (void)prefix_va;
        const uint16_t kNameW[] = {'C',':','\\','T','e','m','p','\\','t','m','p','1','.','t','m','p',0};
        if (out_va) exec.WriteGuestBytes(out_va, kNameW, sizeof(kNameW));
        cpu.regs[0] = uniq ? uniq : 1u;
        return true;
    });

    // CreateDirectory{A,W}: the VFS one (one level, ERROR_ALREADY_EXISTS / ERROR_PATH_NOT_FOUND).
    // These were always-TRUE stubs: The Sims 2's first-run copy of TSData\Res\UserData
    // (Neighborhoods N001..N003, SC4Terrains) "succeeded" without creating anything.
    RegisterImportHandler("CreateDirectoryA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t path_va = 0, sa = 0;
        if (!exec.Pop32(cpu, path_va) || !exec.Pop32(cpu, sa)) return false;
        const std::string p = path_va ? exec.ReadGuestCString(path_va, 1024) : std::string();
        cpu.regs[0] = static_cast<uint32_t>(CreateDirectoryA(p.c_str(), nullptr));
        if (TraceFiles()) std::fprintf(stderr, "[file] CreateDirectory '%s' -> %u (err %u)\n", p.c_str(), cpu.regs[0], GetLastError());
        return true;
    });

    RegisterImportHandler("CreateDirectoryW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t path_va = 0, sa = 0;
        if (!exec.Pop32(cpu, path_va) || !exec.Pop32(cpu, sa)) return false;
        const std::string p = ReadGuestWideUtf8(exec, path_va);
        cpu.regs[0] = static_cast<uint32_t>(CreateDirectoryA(p.c_str(), nullptr));
        if (TraceFiles()) std::fprintf(stderr, "[file] CreateDirectory '%s' -> %u (err %u)\n", p.c_str(), cpu.regs[0], GetLastError());
        return true;
    });

    RegisterImportHandler("LockFileEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a, b, c, d, e, f;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
            !exec.Pop32(cpu, d) || !exec.Pop32(cpu, e) || !exec.Pop32(cpu, f)) return false;
        (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
        cpu.regs[0] = 1u;
        return true;
    });

    RegisterImportHandler("UnlockFileEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a, b, c, d, e;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
            !exec.Pop32(cpu, d) || !exec.Pop32(cpu, e)) return false;
        (void)a; (void)b; (void)c; (void)d; (void)e;
        cpu.regs[0] = 1u;
        return true;
    });

    RegisterImportHandler("LockFile", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a, b, c, d, e;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
            !exec.Pop32(cpu, d) || !exec.Pop32(cpu, e)) return false;
        (void)a; (void)b; (void)c; (void)d; (void)e;
        cpu.regs[0] = 1u;
        return true;
    });

    RegisterImportHandler("UnlockFile", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a, b, c, d, e;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
            !exec.Pop32(cpu, d) || !exec.Pop32(cpu, e)) return false;
        (void)a; (void)b; (void)c; (void)d; (void)e;
        cpu.regs[0] = 1u;
        return true;
    });

    RegisterImportHandler("SetFilePointer", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, dist_lo = 0, dist_hi_va = 0, method = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, dist_lo) || !exec.Pop32(cpu, dist_hi_va) || !exec.Pop32(cpu, method)) return false;
        LONG hi = 0;
        if (dist_hi_va) exec.ReadGuestBytes(dist_hi_va, &hi, 4);
        DWORD pos = SetFilePointer(LookupGuestHandle(h), static_cast<LONG>(dist_lo), dist_hi_va ? &hi : nullptr, method);
        if (dist_hi_va) exec.WriteGuestU32(dist_hi_va, static_cast<uint32_t>(hi));
        cpu.regs[0] = pos;
        return true;
    });

    RegisterImportHandler("SetFilePointerEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, dist_lo = 0, dist_hi = 0, new_fp_va = 0, method = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, dist_lo) || !exec.Pop32(cpu, dist_hi) ||
            !exec.Pop32(cpu, new_fp_va) || !exec.Pop32(cpu, method)) return false;
        LONG hi = static_cast<LONG>(dist_hi);
        DWORD pos = SetFilePointer(LookupGuestHandle(h), static_cast<LONG>(dist_lo), &hi, method);
        if (pos == 0xFFFFFFFFu) {
            cpu.regs[0] = 0u;
        } else {
            if (new_fp_va) {
                exec.WriteGuestU32(new_fp_va, pos);
                exec.WriteGuestU32(new_fp_va + 4, static_cast<uint32_t>(hi));
            }
            cpu.regs[0] = 1u;
        }
        return true;
    });

    RegisterImportHandler("GetFileSize", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, hi_va = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, hi_va)) return false;
        DWORD hi = 0;
        DWORD lo = GetFileSize(LookupGuestHandle(h), hi_va ? &hi : nullptr);
        if (hi_va) exec.WriteGuestU32(hi_va, hi);
        cpu.regs[0] = lo;
        return true;
    });

    RegisterImportHandler("GetFileSizeEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, li_va = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, li_va)) return false;
        DWORD hi = 0;
        DWORD lo = GetFileSize(LookupGuestHandle(h), &hi);
        if (lo == 0xFFFFFFFFu) {
            cpu.regs[0] = 0u;
        } else {
            if (li_va) {
                exec.WriteGuestU32(li_va, lo);
                exec.WriteGuestU32(li_va + 4, hi);
            }
            cpu.regs[0] = 1u;
        }
        return true;
    });

    RegisterImportHandler("WriteFile", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, buf_va = 0, n = 0, written_va = 0, ov = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, buf_va) || !exec.Pop32(cpu, n) ||
            !exec.Pop32(cpu, written_va) || !exec.Pop32(cpu, ov)) return false;
        (void)ov;
        std::vector<uint8_t> tmp(n, 0);
        if (buf_va && n > 0) exec.ReadGuestBytes(buf_va, tmp.data(), n);
        if (h == 0x14u || h == 0x15u) {
            if (n > 0) {
                std::fwrite(tmp.data(), 1, n, stderr);
                std::fflush(stderr);
            }
            if (written_va) exec.WriteGuestU32(written_va, n);
            cpu.regs[0] = 1u;
            return true;
        }
        DWORD bw = 0;
        const BOOL ok = WriteFile(LookupGuestHandle(h), tmp.data(), n, &bw, nullptr);
        if (written_va) exec.WriteGuestU32(written_va, bw);
        cpu.regs[0] = static_cast<uint32_t>(ok);
        return true;
    });

    RegisterImportHandler("GetFileAttributesA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t path_va = 0;
        if (!exec.Pop32(cpu, path_va)) return false;
        const std::string p = path_va ? exec.ReadGuestCString(path_va) : "";
        cpu.regs[0] = GetFileAttributesA(p.c_str());
        return true;
    });

    RegisterImportHandler("GetFileAttributesW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t path_va = 0;
        if (!exec.Pop32(cpu, path_va)) return false;
        const std::string p = ReadGuestWideUtf8(exec, path_va);
        cpu.regs[0] = GetFileAttributesA(p.c_str());
        return true;
    });

    // SetFileAttributes{A,W}(path, attrs): macOS has no hidden/system/archive bits for
    // these files, so it succeeds when the path exists (same lookup as GetFileAttributes).
    auto set_file_attributes = [](HybridCpuState& cpu, X86HybridExecutor& exec, bool wide) -> bool {
        uint32_t path_va = 0, attrs = 0;
        if (!exec.Pop32(cpu, path_va) || !exec.Pop32(cpu, attrs)) return false;
        (void)attrs;
        std::string p;
        if (path_va) {
            if (wide) {
                for (uint32_t i = 0; i < 4096; ++i) {
                    uint16_t ch = 0;
                    if (!exec.ReadGuestBytes(path_va + i * 2, &ch, 2) || ch == 0) break;
                    p.push_back(static_cast<char>(ch & 0xFFu));
                }
            } else {
                p = exec.ReadGuestCString(path_va);
            }
        }
        const bool exists = !p.empty() && GetFileAttributesA(p.c_str()) != 0xFFFFFFFFu;
        if (!exists) SetLastError(2u); // ERROR_FILE_NOT_FOUND
        cpu.regs[0] = exists ? 1u : 0u;
        return true;
    };
    RegisterImportHandler("SetFileAttributesA", [set_file_attributes](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        return set_file_attributes(cpu, exec, false);
    });
    RegisterImportHandler("SetFileAttributesW", [set_file_attributes](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        return set_file_attributes(cpu, exec, true);
    });

    // SetEndOfFile(hFile): the file ends at the current pointer (VFS: fflush + ftruncate).
    // The Sims 2 writes its save .tmp packages, cuts them here and then renames them (MoveFileExA).
    RegisterImportHandler("SetEndOfFile", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0;
        if (!exec.Pop32(cpu, h)) return false;
        cpu.regs[0] = static_cast<uint32_t>(SetEndOfFile(LookupGuestHandle(h)));
        if (TraceFiles()) std::fprintf(stderr, "[file] SetEndOfFile 0x%x -> %u (err %u)\n", h, cpu.regs[0], GetLastError());
        return true;
    });
    // FlushFileBuffers: writes the VFS file's stdio buffer out and fsyncs it (the save loop relies on it and it
    // used to return TRUE without doing anything). The std pseudo handles have nothing to flush: TRUE.
    // Invalid handle: FALSE + ERROR_INVALID_HANDLE; not opened for writing: FALSE + ERROR_ACCESS_DENIED.
    RegisterImportHandler("FlushFileBuffers", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0;
        if (!exec.Pop32(cpu, h)) return false;
        if (h >= 0x10u && h < 0x20u) { SetLastError(0u); cpu.regs[0] = 1u; return true; }
        cpu.regs[0] = (h != 0u && h != 0xFFFFFFFFu) ? static_cast<uint32_t>(FlushFileBuffersHost(LookupGuestHandle(h)))
                                                    : (SetLastError(6u), 0u);
        return true;
    });
    // DeleteFile{A,W} / MoveFile{,Ex}{A,W}: the VFS ones (real disk changes, Win32 LastError).
    // Were always-TRUE stubs: The Sims 2's TempDBSegmentPackedFile_*.tmp save files stayed in
    // Documents and MoveFileExA(..., MOVEFILE_REPLACE_EXISTING) never replaced the package.
    // RemoveDirectory{A,W} is registered in RegisterFileMutationShims (after the misc shims).
    auto read_path = [](X86HybridExecutor& exec, uint32_t va, bool wide) -> std::string {
        if (!va) return std::string();
        return wide ? ReadGuestWideUtf8(exec, va) : exec.ReadGuestCString(va, 1024);
    };
    for (const char* name : {"DeleteFileA", "DeleteFileW"}) {
        const bool wide = name[10] == 'W';
        RegisterImportHandler(name, [wide, read_path](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t path_va = 0;
            if (!exec.Pop32(cpu, path_va)) return false;
            const std::string p = read_path(exec, path_va, wide);
            cpu.regs[0] = static_cast<uint32_t>(DeleteFileA(p.c_str()));
            if (TraceFiles()) std::fprintf(stderr, "[file] DeleteFile '%s' -> %u (err %u)\n", p.c_str(), cpu.regs[0], GetLastError());
            return true;
        });
    }
    for (const char* name : {"MoveFileA", "MoveFileW", "MoveFileExA", "MoveFileExW"}) {
        const std::string n(name);
        const bool wide = n.back() == 'W';
        const bool ex = n.find("Ex") != std::string::npos;
        RegisterImportHandler(name, [wide, ex, read_path](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t src_va = 0, dst_va = 0, flags = 0;
            if (!exec.Pop32(cpu, src_va) || !exec.Pop32(cpu, dst_va)) return false;
            if (ex && !exec.Pop32(cpu, flags)) return false;
            const std::string src = read_path(exec, src_va, wide), dst = read_path(exec, dst_va, wide);
            cpu.regs[0] = static_cast<uint32_t>(MoveFileExA(src.c_str(), dst_va ? dst.c_str() : nullptr, flags));
            if (TraceFiles()) std::fprintf(stderr, "[file] MoveFile '%s' -> '%s' flags 0x%x = %u (err %u)\n", src.c_str(), dst.c_str(), flags, cpu.regs[0], GetLastError());
            return true;
        });
    }
    // CopyFile{A,W}(existing, new, bFailIfExists): the VFS copy (atomic target, Win32 errors).
    // Was an always-TRUE stub that copied nothing (see CreateDirectory above).
    for (const char* cf : {"CopyFileA", "CopyFileW"}) {
        const bool wide = cf[8] == 'W';
        RegisterImportHandler(cf, [wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t src_va = 0, dst_va = 0, fail_if_exists = 0;
            if (!exec.Pop32(cpu, src_va) || !exec.Pop32(cpu, dst_va) || !exec.Pop32(cpu, fail_if_exists)) return false;
            auto rd = [&](uint32_t va) { return wide ? ReadGuestWideUtf8(exec, va) : (va ? exec.ReadGuestCString(va, 1024) : std::string()); };
            const std::string src = rd(src_va), dst = rd(dst_va);
            cpu.regs[0] = static_cast<uint32_t>(CopyFileA(src.c_str(), dst.c_str(), fail_if_exists ? WIN32_TRUE : WIN32_FALSE));
            if (TraceFiles()) std::fprintf(stderr, "[file] CopyFile '%s' -> '%s' = %u (err %u)\n", src.c_str(), dst.c_str(), cpu.regs[0], GetLastError());
            return true;
        });
    }

    // SRWLock / ConditionVariable / InitOnce
    RegisterImportHandler("InitializeSRWLock", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false;
        if (p) exec.WriteGuestU32(p, 0u);
        return true;
    });
    RegisterImportHandler("AcquireSRWLockExclusive", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; return true;
    });
    RegisterImportHandler("ReleaseSRWLockExclusive", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; return true;
    });
    RegisterImportHandler("TryAcquireSRWLockExclusive", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("AcquireSRWLockShared", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; return true;
    });
    RegisterImportHandler("ReleaseSRWLockShared", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; return true;
    });
    RegisterImportHandler("TryAcquireSRWLockShared", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("InitializeConditionVariable", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; if (p) exec.WriteGuestU32(p, 0u); return true;
    });
    RegisterImportHandler("WakeConditionVariable", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; return true;
    });
    RegisterImportHandler("WakeAllConditionVariable", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; return true;
    });
    RegisterImportHandler("SleepConditionVariableCS", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a, b, c; if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c)) return false;
        (void)a; (void)b; (void)c; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SleepConditionVariableSRW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a, b, c, d; if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) || !exec.Pop32(cpu, d)) return false;
        (void)a; (void)b; (void)c; (void)d; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("InitOnceInitialize", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; if (p) exec.WriteGuestU32(p, 0u); return true;
    });
    RegisterImportHandler("InitOnceBeginInitialize", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t io_va, flags, pend_va, ctx_va;
        if (!exec.Pop32(cpu, io_va) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, pend_va) || !exec.Pop32(cpu, ctx_va)) return false;
        (void)flags;
        uint32_t cur = 0;
        if (io_va) exec.ReadGuestU32(io_va, cur);
        bool done = (cur & 2u) != 0;
        if (pend_va) exec.WriteGuestU32(pend_va, done ? 0u : 1u);
        if (done && ctx_va) exec.WriteGuestU32(ctx_va, cur & ~3u);
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("InitOnceComplete", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t io_va, flags, ctx;
        if (!exec.Pop32(cpu, io_va) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, ctx)) return false;
        (void)flags;
        if (io_va) exec.WriteGuestU32(io_va, 2u | (ctx & ~3u));
        cpu.regs[0] = 1u;
        return true;
    });

    // Named Pipes
    RegisterImportHandler("CreateNamedPipeW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 8; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x310u;
        return true;
    });
    RegisterImportHandler("CreateNamedPipeA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 8; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x310u;
        return true;
    });
    RegisterImportHandler("ConnectNamedPipe", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, ov = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, ov)) return false;
        (void)h; (void)ov; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("DisconnectNamedPipe", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SetNamedPipeHandleState", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });

    // Processes, Handles & Synchronization
    RegisterImportHandler("OpenProcess", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t access = 0, inherit = 0, pid = 0;
        if (!exec.Pop32(cpu, access) || !exec.Pop32(cpu, inherit) || !exec.Pop32(cpu, pid)) return false;
        (void)access; (void)inherit;
        if (pid == 0u) { // the System Idle Process: Windows refuses it (ERROR_INVALID_PARAMETER)
            SetLastError(87u);
            cpu.regs[0] = 0u;
            return true;
        }
        cpu.regs[0] = (pid == 0x1000u) ? 0xFFFFFFFEu : (0x5000u + (pid & 0xFFFu));
        return true;
    });
    RegisterImportHandler("DuplicateHandle", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t src_proc = 0, src_h = 0, dst_proc = 0, dst_h_ptr = 0, access = 0, inherit = 0, opts = 0;
        if (!exec.Pop32(cpu, src_proc) || !exec.Pop32(cpu, src_h) || !exec.Pop32(cpu, dst_proc) ||
            !exec.Pop32(cpu, dst_h_ptr) || !exec.Pop32(cpu, access) || !exec.Pop32(cpu, inherit) ||
            !exec.Pop32(cpu, opts)) return false;
        (void)src_proc; (void)dst_proc; (void)access; (void)inherit; (void)opts;
        if (dst_h_ptr != 0) exec.WriteGuestU32(dst_h_ptr, src_h);
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("SetHandleInformation", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetHandleInformation", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, flags_ptr = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, flags_ptr)) return false;
        (void)h;
        if (flags_ptr != 0) exec.WriteGuestU32(flags_ptr, 0u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetExitCodeProcess", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, code_ptr = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, code_ptr)) return false;
        (void)h;
        if (code_ptr != 0) exec.WriteGuestU32(code_ptr, 259u); // STILL_ACTIVE
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetProcessTimes", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, c = 0, e = 0, k = 0, u = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, c) || !exec.Pop32(cpu, e) ||
            !exec.Pop32(cpu, k) || !exec.Pop32(cpu, u)) return false;
        (void)h;
        for (uint32_t ptr : {c, e, k, u}) {
            if (ptr != 0) { exec.WriteGuestU32(ptr, 0u); exec.WriteGuestU32(ptr + 4u, 0u); }
        }
        cpu.regs[0] = 1u; return true;
    });

    // ProcThreadAttributeList & Process Launch
    RegisterImportHandler("InitializeProcThreadAttributeList", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t list_ptr = 0, count = 0, flags = 0, size_ptr = 0;
        if (!exec.Pop32(cpu, list_ptr) || !exec.Pop32(cpu, count) ||
            !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, size_ptr)) return false;
        (void)flags;
        if (size_ptr == 0) { SetLastError(87u); cpu.regs[0] = 0u; return true; }
        uint32_t cap = 0;
        exec.ReadGuestU32(size_ptr, cap);
        const uint32_t needed = 64u + (count & 0xFFu) * 16u;
        if (list_ptr == 0 || cap < needed) {
            exec.WriteGuestU32(size_ptr, needed);
            SetLastError(122u); // ERROR_INSUFFICIENT_BUFFER
            cpu.regs[0] = 0u;
            return true;
        }
        std::vector<uint8_t> zeros(needed, 0);
        exec.WriteGuestBytes(list_ptr, zeros.data(), zeros.size());
        exec.WriteGuestU32(size_ptr, needed);
        SetLastError(0u);
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("UpdateProcThreadAttribute", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 7; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        SetLastError(0u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("DeleteProcThreadAttributeList", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t list_ptr = 0; if (!exec.Pop32(cpu, list_ptr)) return false;
        (void)list_ptr; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("CreateProcessW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t args[10]{};
        for (int i = 0; i < 10; ++i) { if (!exec.Pop32(cpu, args[i])) return false; }
        (void)args;
        SetLastError(2u); // ERROR_FILE_NOT_FOUND
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("CreateProcessA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t args[10]{};
        for (int i = 0; i < 10; ++i) { if (!exec.Pop32(cpu, args[i])) return false; }
        (void)args;
        SetLastError(2u); // ERROR_FILE_NOT_FOUND
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("GetProcessId", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        (void)h; cpu.regs[0] = 0x1000u; return true;
    });
    RegisterImportHandler("GetProcessHandleCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, cnt_ptr = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, cnt_ptr)) return false;
        (void)h; if (cnt_ptr) exec.WriteGuestU32(cnt_ptr, 16u);
        cpu.regs[0] = 1u; return true;
    });

    // FormatMessage & Global/Local Memory
    RegisterImportHandler("FormatMessageA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t flags = 0, src = 0, msg_id = 0, lang_id = 0, buf_va = 0, nsize = 0, args = 0;
        if (!exec.Pop32(cpu, flags) || !exec.Pop32(cpu, src) || !exec.Pop32(cpu, msg_id) ||
            !exec.Pop32(cpu, lang_id) || !exec.Pop32(cpu, buf_va) || !exec.Pop32(cpu, nsize) ||
            !exec.Pop32(cpu, args)) return false;
        (void)src; (void)lang_id; (void)args;
        char msg[64]{};
        std::snprintf(msg, sizeof(msg), "Win32 status 0x%08X", msg_id);
        const uint32_t msg_len = static_cast<uint32_t>(std::strlen(msg));
        if ((flags & 0x00000100u) != 0) { // FORMAT_MESSAGE_ALLOCATE_BUFFER
            if (buf_va == 0) { SetLastError(87u); cpu.regs[0] = 0u; return true; }
            uint32_t alloc_bytes = std::max<uint32_t>(msg_len + 1u, nsize);
            uint32_t dst = exec.GuestAlloc(alloc_bytes);
            if (dst == 0) { cpu.regs[0] = 0u; return true; }
            exec.WriteGuestBytes(dst, msg, msg_len + 1u);
            exec.WriteGuestU32(buf_va, dst);
            cpu.regs[0] = msg_len;
            return true;
        }
        if (buf_va == 0 || nsize == 0) { SetLastError(87u); cpu.regs[0] = 0u; return true; }
        uint32_t copy_len = std::min<uint32_t>(msg_len, nsize - 1u);
        if (copy_len > 0) exec.WriteGuestBytes(buf_va, msg, copy_len);
        uint8_t nul = 0;
        exec.WriteGuestBytes(buf_va + copy_len, &nul, 1);
        cpu.regs[0] = copy_len;
        return true;
    });
    RegisterImportHandler("FormatMessageW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t flags = 0, src = 0, msg_id = 0, lang_id = 0, buf_va = 0, nsize = 0, args = 0;
        if (!exec.Pop32(cpu, flags) || !exec.Pop32(cpu, src) || !exec.Pop32(cpu, msg_id) ||
            !exec.Pop32(cpu, lang_id) || !exec.Pop32(cpu, buf_va) || !exec.Pop32(cpu, nsize) ||
            !exec.Pop32(cpu, args)) return false;
        (void)src; (void)lang_id; (void)args;
        char msg[64]{};
        std::snprintf(msg, sizeof(msg), "Win32 status 0x%08X", msg_id);
        const uint32_t msg_len = static_cast<uint32_t>(std::strlen(msg));
        std::vector<uint16_t> wmsg(msg_len + 1u, 0);
        for (uint32_t i = 0; i < msg_len; ++i) wmsg[i] = static_cast<uint8_t>(msg[i]);
        if ((flags & 0x00000100u) != 0) { // FORMAT_MESSAGE_ALLOCATE_BUFFER
            if (buf_va == 0) { SetLastError(87u); cpu.regs[0] = 0u; return true; }
            uint32_t alloc_chars = std::max<uint32_t>(msg_len + 1u, nsize);
            uint32_t dst = exec.GuestAlloc(alloc_chars * 2u);
            if (dst == 0) { cpu.regs[0] = 0u; return true; }
            exec.WriteGuestBytes(dst, wmsg.data(), (msg_len + 1u) * 2u);
            exec.WriteGuestU32(buf_va, dst);
            cpu.regs[0] = msg_len;
            return true;
        }
        if (buf_va == 0 || nsize == 0) { SetLastError(87u); cpu.regs[0] = 0u; return true; }
        uint32_t copy_len = std::min<uint32_t>(msg_len, nsize - 1u);
        if (copy_len > 0) exec.WriteGuestBytes(buf_va, wmsg.data(), copy_len * 2u);
        uint16_t nul = 0;
        exec.WriteGuestBytes(buf_va + copy_len * 2u, &nul, 2);
        cpu.regs[0] = copy_len;
        return true;
    });
    RegisterImportHandler("GlobalAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t flags = 0, bytes = 0;
        if (!exec.Pop32(cpu, flags) || !exec.Pop32(cpu, bytes)) return false;
        cpu.regs[0] = exec.HeapAllocBlock(bytes, (flags & 0x40u) != 0); // GMEM_ZEROINIT
        return true;
    });
    RegisterImportHandler("GlobalReAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, bytes = 0, flags = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, bytes) || !exec.Pop32(cpu, flags)) return false;
        cpu.regs[0] = exec.HeapReAllocBlock(h, bytes, false, (flags & 0x40u) != 0);
        return true;
    });
    RegisterImportHandler("GlobalFree", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        if (h) exec.HeapFreeBlock(h);
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("GlobalLock", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; cpu.regs[0] = h; return true;
    });
    RegisterImportHandler("GlobalUnlock", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GlobalSize", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        const uint32_t sz = exec.HeapBlockSize(h);
        cpu.regs[0] = (sz == 0xFFFFFFFFu) ? 0u : sz; return true;
    });
    RegisterImportHandler("LocalLock", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; cpu.regs[0] = h; return true;
    });
    RegisterImportHandler("LocalUnlock", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("LocalReAlloc", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, bytes = 0, flags = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, bytes) || !exec.Pop32(cpu, flags)) return false;
        cpu.regs[0] = exec.HeapReAllocBlock(h, bytes, false, (flags & 0x40u) != 0); // LMEM_ZEROINIT
        return true;
    });

    // Threading APIs (multihilo cooperativo)
    RegisterImportHandler("CreateThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sa = 0, stack_sz = 0, start_va = 0, param = 0, flags = 0, tid_va = 0;
        if (!exec.Pop32(cpu, sa) || !exec.Pop32(cpu, stack_sz) || !exec.Pop32(cpu, start_va) ||
            !exec.Pop32(cpu, param) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, tid_va)) return false;
        (void)sa; (void)stack_sz;
        uint32_t tid = 0;
        uint32_t h = exec.SpawnThread(start_va, param, flags, tid);
        if (tid_va != 0 && h != 0) exec.WriteGuestU32(tid_va, tid);
        cpu.regs[0] = h;
        return true;
    });
    RegisterImportHandler("ResumeThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        cpu.regs[0] = exec.ResumeGuestThread(h); return true; // previous suspend count
    });
    RegisterImportHandler("SuspendThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        cpu.regs[0] = exec.SuspendGuestThread(h); return true; // previous suspend count
    });
    RegisterImportHandler("SwitchToThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        exec.RequestYield(); cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("TerminateThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, code = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, code)) return false;
        if (h == 0xFFFFFFFEu || h == exec.CurrentThreadHandle()) {
            // Terminating yourself: leave through the exit sentinel like ExitThread.
            cpu.regs[0] = code; cpu.eip = kReturnSentinel; return true;
        }
        cpu.regs[0] = exec.TerminateGuestThread(h, code) ? 1u : 0u;
        return true;
    });
    RegisterImportHandler("SetThreadAffinityMask", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, mask = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, mask)) return false;
        (void)h; (void)mask; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SetThreadIdealProcessor", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, proc = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, proc)) return false;
        (void)h; (void)proc; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("OpenThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t access = 0, inherit = 0, tid = 0;
        if (!exec.Pop32(cpu, access) || !exec.Pop32(cpu, inherit) || !exec.Pop32(cpu, tid)) return false;
        (void)access; (void)inherit; (void)tid; cpu.regs[0] = 0x320u; return true;
    });
    RegisterImportHandler("GetThreadTimes", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, c = 0, e = 0, k = 0, u = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, c) || !exec.Pop32(cpu, e) ||
            !exec.Pop32(cpu, k) || !exec.Pop32(cpu, u)) return false;
        (void)h;
        for (uint32_t ptr : {c, e, k, u}) {
            if (ptr != 0) { exec.WriteGuestU32(ptr, 0u); exec.WriteGuestU32(ptr + 4u, 0u); }
        }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("ExitThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t code = 0; if (!exec.Pop32(cpu, code)) return false;
        cpu.regs[0] = code; cpu.eip = kReturnSentinel; return true;
    });
    RegisterImportHandler("SetThreadDescription", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, desc = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, desc)) return false;
        (void)h; (void)desc; cpu.regs[0] = 0u; return true; // S_OK
    });
    RegisterImportHandler("GetThreadDescription", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, out_va = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, out_va)) return false;
        (void)h;
        if (out_va != 0) {
            uint32_t p = exec.GuestAlloc(16u);
            if (p) { uint16_t nul = 0; exec.WriteGuestBytes(p, &nul, 2); }
            exec.WriteGuestU32(out_va, p);
        }
        cpu.regs[0] = 0u; return true; // S_OK
    });
    RegisterImportHandler("GetThreadId", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        cpu.regs[0] = (h >= 0x320u && h < 0x3E0u) ? (1002u + (h - 0x320u)) : 1001u;
        return true;
    });

    // Waitable Timers & Timer Queues
    RegisterImportHandler("CreateWaitableTimerA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x260u; return true;
    });
    RegisterImportHandler("CreateWaitableTimerW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x260u; return true;
    });
    RegisterImportHandler("CreateWaitableTimerExW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 0x260u; return true;
    });
    RegisterImportHandler("SetWaitableTimer", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 6; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CancelWaitableTimer", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("CreateTimerQueue", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0x270u; return true;
    });
    RegisterImportHandler("CreateTimerQueueTimer", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t out_ptr = 0;
        if (!exec.Pop32(cpu, out_ptr)) return false;
        for (int i = 0; i < 6; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        if (out_ptr != 0) exec.WriteGuestU32(out_ptr, 0x271u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("DeleteTimerQueueTimer", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 3; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("DeleteTimerQueueEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 2; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetActiveProcessorCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t g = 0; if (!exec.Pop32(cpu, g)) return false; (void)g; cpu.regs[0] = 4u; return true;
    });
    RegisterImportHandler("GetMaximumProcessorCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t g = 0; if (!exec.Pop32(cpu, g)) return false; (void)g; cpu.regs[0] = 4u; return true;
    });
    RegisterImportHandler("GetActiveProcessorGroupCount", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 1u; return true;
    });

    // Exceptions / SEH helpers
    // RaiseException and RtlUnwind: RegisterSehShims (below), registered after the misc shims.
    RegisterImportHandler("UnhandledExceptionFilter", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t info = 0; if (!exec.Pop32(cpu, info)) return false;
        // EXCEPTION_POINTERS { ExceptionRecord, ContextRecord }: the CRT's top-level __except
        // (_XcptFilter) lands here for an exception nobody caught; the game then exits.
        uint32_t rec = 0, code = 0, ret = 0;
        if (info && exec.ReadGuestU32(info, rec) && rec) exec.ReadGuestU32(rec, code);
        if (exec.ReadGuestU32(info + 4u, ret) && ret) exec.ReadGuestU32(ret + 0xB8u, ret); // CONTEXT.Eip
        std::fprintf(stderr, "[x86 SEH] UnhandledExceptionFilter: code=0x%08X eip=0x%08x (uncaught; the CRT ends the program)\n", code, ret);
        cpu.regs[0] = 1u; return true; // EXCEPTION_EXECUTE_HANDLER
    });
    RegisterImportHandler("AddVectoredExceptionHandler", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t first = 0, handler = 0;
        if (!exec.Pop32(cpu, first) || !exec.Pop32(cpu, handler)) return false;
        (void)first; (void)handler; cpu.regs[0] = 0x7001u; return true;
    });
    RegisterImportHandler("RemoveVectoredExceptionHandler", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1u; return true;
    });

    // PriorityBoost, Affinity, Wow64, System Directories, LCID & Version Info
    RegisterImportHandler("SetThreadPriorityBoost", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, dis = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, dis)) return false;
        (void)h; (void)dis; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetThreadPriorityBoost", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, out = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, out)) return false;
        (void)h; if (out) exec.WriteGuestU32(out, 0u); cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SetProcessPriorityBoost", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, dis = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, dis)) return false;
        (void)h; (void)dis; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetProcessPriorityBoost", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, out = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, out)) return false;
        (void)h; if (out) exec.WriteGuestU32(out, 0u); cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetProcessAffinityMask", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, pm = 0, sm = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, pm) || !exec.Pop32(cpu, sm)) return false;
        (void)h; if (pm) exec.WriteGuestU32(pm, 0x0Fu); if (sm) exec.WriteGuestU32(sm, 0x0Fu);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("SetProcessAffinityMask", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, m = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, m)) return false;
        (void)h; (void)m; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetSystemTimes", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t i = 0, k = 0, u = 0;
        if (!exec.Pop32(cpu, i) || !exec.Pop32(cpu, k) || !exec.Pop32(cpu, u)) return false;
        for (uint32_t p : {i, k, u}) { if (p) { exec.WriteGuestU32(p, 0u); exec.WriteGuestU32(p + 4u, 0u); } }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("IsWow64Process", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, out = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, out)) return false;
        (void)h; if (out) exec.WriteGuestU32(out, 1u); cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetNativeSystemInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t si = 0; if (!exec.Pop32(cpu, si)) return false;
        if (si) {
            std::vector<uint8_t> zeros(36, 0);
            exec.WriteGuestBytes(si, zeros.data(), zeros.size());
            exec.WriteGuestU32(si + 4u, 0x1000u);   // dwPageSize
            exec.WriteGuestU32(si + 8u, 0x10000u);  // lpMinimumApplicationAddress
            exec.WriteGuestU32(si + 12u, 0x7FFEFFFFu);
            exec.WriteGuestU32(si + 16u, 0x0Fu);    // dwActiveProcessorMask
            exec.WriteGuestU32(si + 20u, 4u);       // dwNumberOfProcessors
            exec.WriteGuestU32(si + 24u, 586u);     // dwProcessorType
            exec.WriteGuestU32(si + 28u, 0x10000u); // dwAllocationGranularity
        }
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("GetSystemDirectoryA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0, sz = 0; if (!exec.Pop32(cpu, buf) || !exec.Pop32(cpu, sz)) return false;
        const char kSys[] = "C:\\Windows\\System32";
        const uint32_t len = static_cast<uint32_t>(sizeof(kSys) - 1);
        if (buf && sz > len) exec.WriteGuestBytes(buf, kSys, len + 1);
        cpu.regs[0] = (sz > len) ? len : (len + 1); return true;
    });
    RegisterImportHandler("GetSystemDirectoryW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0, sz = 0; if (!exec.Pop32(cpu, buf) || !exec.Pop32(cpu, sz)) return false;
        const char kSys[] = "C:\\Windows\\System32";
        const uint32_t len = static_cast<uint32_t>(sizeof(kSys) - 1);
        if (buf && sz > len) {
            std::vector<uint16_t> w(len + 1, 0);
            for (uint32_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(kSys[i]);
            exec.WriteGuestBytes(buf, w.data(), w.size() * 2u);
        }
        cpu.regs[0] = (sz > len) ? len : (len + 1); return true;
    });
    RegisterImportHandler("GetWindowsDirectoryA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0, sz = 0; if (!exec.Pop32(cpu, buf) || !exec.Pop32(cpu, sz)) return false;
        const char kWin[] = "C:\\Windows";
        const uint32_t len = static_cast<uint32_t>(sizeof(kWin) - 1);
        if (buf && sz > len) exec.WriteGuestBytes(buf, kWin, len + 1);
        cpu.regs[0] = (sz > len) ? len : (len + 1); return true;
    });
    RegisterImportHandler("GetWindowsDirectoryW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0, sz = 0; if (!exec.Pop32(cpu, buf) || !exec.Pop32(cpu, sz)) return false;
        const char kWin[] = "C:\\Windows";
        const uint32_t len = static_cast<uint32_t>(sizeof(kWin) - 1);
        if (buf && sz > len) {
            std::vector<uint16_t> w(len + 1, 0);
            for (uint32_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(kWin[i]);
            exec.WriteGuestBytes(buf, w.data(), w.size() * 2u);
        }
        cpu.regs[0] = (sz > len) ? len : (len + 1); return true;
    });
    RegisterImportHandler("GetUserDefaultLCID", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = GetGuestLcid(); return true; // guest language (SetGuestLcid); en-US by default
    });
    RegisterImportHandler("GetSystemDefaultLCID", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = GetGuestLcid(); return true;
    });
    RegisterImportHandler("GetUserDefaultUILanguage", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = GetGuestLcid(); return true;
    });
    RegisterImportHandler("GetSystemDefaultUILanguage", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = GetGuestLcid(); return true;
    });
    RegisterImportHandler("VerSetConditionMask", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t lo = 0, hi = 0, tm = 0, cond = 0;
        if (!exec.Pop32(cpu, lo) || !exec.Pop32(cpu, hi) || !exec.Pop32(cpu, tm) || !exec.Pop32(cpu, cond)) return false;
        cpu.regs[0] = lo | tm | cond; cpu.regs[2] = hi; return true;
    });
    RegisterImportHandler("VerifyVersionInfoA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("VerifyVersionInfoW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        for (int i = 0; i < 4; ++i) { uint32_t d = 0; if (!exec.Pop32(cpu, d)) return false; }
        cpu.regs[0] = 1u; return true;
    });

    // Extended File Attributes, Directory Search, Paths & Disk/Volume Info
    auto fill_attr_data = [&](X86HybridExecutor& exec, const std::string& p, uint32_t info_va) -> uint32_t {
        DWORD attrs = GetFileAttributesA(p.c_str());
        if (attrs == 0xFFFFFFFFu) { SetLastError(2u); return 0u; }
        if (info_va) {
            std::vector<uint8_t> fad(36, 0);
            exec.WriteGuestBytes(info_va, fad.data(), fad.size());
            exec.WriteGuestU32(info_va, static_cast<uint32_t>(attrs));
            struct stat sb{};
            if (::stat(Win32Vfs::Instance().ResolvePath(p, false).c_str(), &sb) == 0) { // real dates (they were 0)
                const uint64_t times[3] = {TimespecToFileTime(sb.st_birthtimespec), TimespecToFileTime(sb.st_atimespec),
                                           TimespecToFileTime(sb.st_mtimespec)};
                exec.WriteGuestBytes(info_va + 4u, times, sizeof(times));
            }
            if ((attrs & 0x10u) == 0) {
                HANDLE h = CreateFileA(p.c_str(), 0x80000000u, 1u, nullptr, 3u, 0u, nullptr);
                if (h != nullptr && h != reinterpret_cast<HANDLE>(static_cast<intptr_t>(-1))) {
                    DWORD hi = 0;
                    DWORD lo = GetFileSize(h, &hi);
                    CloseHandle(h);
                    if (lo != 0xFFFFFFFFu) {
                        exec.WriteGuestU32(info_va + 28u, static_cast<uint32_t>(hi));
                        exec.WriteGuestU32(info_va + 32u, static_cast<uint32_t>(lo));
                    }
                }
            }
        }
        return 1u;
    };
    RegisterImportHandler("GetFileAttributesExA", [fill_attr_data](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t path_va = 0, lvl = 0, info_va = 0;
        if (!exec.Pop32(cpu, path_va) || !exec.Pop32(cpu, lvl) || !exec.Pop32(cpu, info_va)) return false;
        (void)lvl;
        const std::string p = path_va ? exec.ReadGuestCString(path_va, 4096) : "";
        cpu.regs[0] = fill_attr_data(exec, p, info_va);
        return true;
    });
    RegisterImportHandler("GetFileAttributesExW", [fill_attr_data](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t path_va = 0, lvl = 0, info_va = 0;
        if (!exec.Pop32(cpu, path_va) || !exec.Pop32(cpu, lvl) || !exec.Pop32(cpu, info_va)) return false;
        (void)lvl;
        std::string p;
        if (path_va) {
            for (uint32_t i = 0; i < 4096; ++i) {
                uint16_t ch = 0;
                if (!exec.ReadGuestBytes(path_va + i * 2, &ch, 2) || ch == 0) break;
                p.push_back(static_cast<char>(ch & 0xFFu));
            }
        }
        cpu.regs[0] = fill_attr_data(exec, p, info_va);
        return true;
    });
    // BY_HANDLE_FILE_INFORMATION (52 bytes) from fstat: attributes, the three FILETIMEs, volume serial, size,
    // link count and file index. An invalid or non-file handle fails with ERROR_INVALID_HANDLE (it was TRUE
    // with zero dates).
    RegisterImportHandler("GetFileInformationByHandle", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, info_va = 0;
        if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, info_va)) return false;
        HostFileInfo fi;
        if (h == 0u || h == 0xFFFFFFFFu || !QueryFileInfoHost(LookupGuestHandle(h), &fi)) {
            if (h == 0u || h == 0xFFFFFFFFu) SetLastError(6u);
            cpu.regs[0] = 0u;
            return true;
        }
        if (info_va) {
            uint8_t buf[52] = {};
            auto put32 = [&](size_t off, uint32_t v) { std::memcpy(buf + off, &v, 4); };
            auto put64 = [&](size_t off, uint64_t v) { std::memcpy(buf + off, &v, 8); };
            put32(0, (fi.is_directory ? 0x10u : 0x20u) | (fi.read_only ? 0x1u : 0u)); // as FindFirstFile reports them
            put64(4, fi.creation_time);
            put64(12, fi.access_time);
            put64(20, fi.write_time);
            put32(28, fi.volume_serial);
            put32(32, static_cast<uint32_t>(fi.size >> 32));
            put32(36, static_cast<uint32_t>(fi.size));
            put32(40, fi.links);
            put32(44, static_cast<uint32_t>(fi.file_index >> 32));
            put32(48, static_cast<uint32_t>(fi.file_index));
            exec.WriteGuestBytes(info_va, buf, sizeof(buf));
        }
        cpu.regs[0] = 1u;
        return true;
    });
    struct FindEntry {
        std::string name;
        bool is_dir = false;
        uint64_t size = 0;
        uint64_t mtime = 0x01DB000000000000ull; // FILETIME (100 ns since 1601)
        uint64_t ctime = 0; // creation / last access; 0 = same as mtime
        uint64_t atime = 0;
        bool read_only = false;
    };
    struct FindSearchState {
        std::vector<FindEntry> entries;
        size_t index = 0;
    };
    auto find_searches = std::make_shared<std::unordered_map<uint32_t, FindSearchState>>();
    auto next_find_handle = std::make_shared<uint32_t>(0x5000u);

    auto match_wildcard_ci = [](const std::string& pat, const std::string& str) -> bool {
        if (pat == "*" || pat == "*.*") return true;
        size_t p = 0, s = 0, star = std::string::npos, ss = 0;
        auto eq_ci = [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
        };
        while (s < str.size()) {
            if (p < pat.size() && (pat[p] == '?' || eq_ci(pat[p], str[s]))) {
                ++p; ++s;
            } else if (p < pat.size() && pat[p] == '*') {
                star = p++;
                ss = s;
            } else if (star != std::string::npos) {
                p = star + 1;
                s = ++ss;
            } else {
                return false;
            }
        }
        while (p < pat.size() && pat[p] == '*') ++p;
        return p == pat.size();
    };

    auto write_find_data = [](X86HybridExecutor& exec, uint32_t out_va, const FindEntry& ent, bool wide) {
        if (!out_va) return;
        const uint32_t total = wide ? 592u : 320u;
        std::vector<uint8_t> buf(total, 0);
        // FILE_ATTRIBUTE_DIRECTORY, or FILE_ATTRIBUTE_ARCHIVE as NTFS reports installed/copied files.
        const uint32_t attrs = (ent.is_dir ? 0x10u : 0x20u) | (ent.read_only ? 0x1u : 0u);
        const uint32_t sz_lo = static_cast<uint32_t>(ent.size & 0xFFFFFFFFull);
        const uint32_t sz_hi = static_cast<uint32_t>(ent.size >> 32);
        const uint64_t ft = ent.mtime;
        const uint64_t ct = ent.ctime ? ent.ctime : ft;
        const uint64_t at = ent.atime ? ent.atime : ft;
        std::memcpy(buf.data() + 0, &attrs, 4);
        std::memcpy(buf.data() + 4, &ct, 8);
        std::memcpy(buf.data() + 12, &at, 8);
        std::memcpy(buf.data() + 20, &ft, 8);
        std::memcpy(buf.data() + 28, &sz_hi, 4);
        std::memcpy(buf.data() + 32, &sz_lo, 4);
        if (!wide) {
            const size_t n = std::min<size_t>(ent.name.size(), 259u);
            std::memcpy(buf.data() + 44, ent.name.data(), n);
        } else {
            const std::vector<uint16_t> w = Utf8ToUtf16(ent.name);
            const size_t n = std::min<size_t>(w.size(), 259u);
            std::memcpy(buf.data() + 44, w.data(), n * 2);
        }
        exec.WriteGuestBytes(out_va, buf.data(), buf.size());
    };

    auto start_find = [find_searches, next_find_handle, match_wildcard_ci, write_find_data](
                          X86HybridExecutor& exec, const std::string& win_pat, uint32_t out_va, bool wide) -> uint32_t {
        std::string norm = win_pat;
        std::replace(norm.begin(), norm.end(), '\\', '/');
        if (norm.empty()) {
            SetLastError(2u);
            return 0xFFFFFFFFu;
        }
        // A trailing backslash names no file: FindFirstFile fails (documented Win32 behaviour).
        if (norm.back() == '/') {
            SetLastError(2u); // ERROR_FILE_NOT_FOUND
            return 0xFFFFFFFFu;
        }
        std::string dir_part = ".";
        std::string file_pat = norm;
        const size_t slash = norm.rfind('/');
        if (slash != std::string::npos) {
            dir_part = norm.substr(0, slash + 1);
            file_pat = norm.substr(slash + 1);
        }
        const std::string resolved_dir = Win32Vfs::Instance().ResolvePath(dir_part);
        std::error_code ec;
        if (!std::filesystem::is_directory(resolved_dir, ec)) {
            SetLastError(3u); // ERROR_PATH_NOT_FOUND
            return 0xFFFFFFFFu;
        }
        FindSearchState st;
        if (match_wildcard_ci(file_pat, ".")) st.entries.push_back({".", true, 0});
        if (match_wildcard_ci(file_pat, "..")) st.entries.push_back({"..", true, 0});
        const size_t dots = st.entries.size();
        for (const auto& entry : std::filesystem::directory_iterator(resolved_dir, ec)) {
            const std::string fname = entry.path().filename().string();
            if (!match_wildcard_ci(file_pat, fname) || IsMacMetadataFile(resolved_dir, fname)) continue;
            const bool is_dir = entry.is_directory(ec);
            const uint64_t fsz = is_dir ? 0ull : static_cast<uint64_t>(entry.file_size(ec));
            FindEntry fe{fname, is_dir, fsz};
            struct stat sb{};
            if (::stat(entry.path().c_str(), &sb) == 0) {
                fe.mtime = TimespecToFileTime(sb.st_mtimespec);
                fe.ctime = TimespecToFileTime(sb.st_birthtimespec);
                fe.atime = TimespecToFileTime(sb.st_atimespec);
                fe.read_only = !is_dir && (sb.st_mode & S_IWUSR) == 0;
            }
            st.entries.push_back(std::move(fe));
        }
        // NTFS returns a directory in upper-cased name order; APFS iteration order is arbitrary.
        auto upper = [](std::string v) {
            for (char& c : v) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return v;
        };
        std::sort(st.entries.begin() + static_cast<std::ptrdiff_t>(dots), st.entries.end(),
                  [&](const FindEntry& a, const FindEntry& b) { return upper(a.name) < upper(b.name); });
        if (st.entries.empty()) {
            SetLastError(2u);
            return 0xFFFFFFFFu;
        }
        write_find_data(exec, out_va, st.entries[0], wide);
        st.index = 1;
        const uint32_t handle = (*next_find_handle)++;
        (*find_searches)[handle] = std::move(st);
        SetLastError(0u);
        return handle;
    };

    for (const char* ff2 : {"FindFirstFileA", "FindFirstFileW"}) {
        const bool wide = (std::strcmp(ff2, "FindFirstFileW") == 0);
        RegisterImportHandler(ff2, [wide, start_find](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t pat_va = 0, out_va = 0;
            if (!exec.Pop32(cpu, pat_va) || !exec.Pop32(cpu, out_va)) return false;
            std::string pat;
            if (pat_va) {
                pat = wide ? ReadGuestWideUtf8(exec, pat_va, 1024) : exec.ReadGuestCString(pat_va, 1024);
            }
            cpu.regs[0] = start_find(exec, pat, out_va, wide);
            return true;
        });
    }
    for (const char* ffe6 : {"FindFirstFileExA", "FindFirstFileExW"}) {
        const bool wide = (std::strcmp(ffe6, "FindFirstFileExW") == 0);
        RegisterImportHandler(ffe6, [wide, start_find](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t pat_va = 0, info_lvl = 0, out_va = 0, search_op = 0, filter = 0, flags = 0;
            if (!exec.Pop32(cpu, pat_va) || !exec.Pop32(cpu, info_lvl) || !exec.Pop32(cpu, out_va) ||
                !exec.Pop32(cpu, search_op) || !exec.Pop32(cpu, filter) || !exec.Pop32(cpu, flags)) return false;
            (void)info_lvl; (void)search_op; (void)filter; (void)flags;
            std::string pat;
            if (pat_va) {
                pat = wide ? ReadGuestWideUtf8(exec, pat_va, 1024) : exec.ReadGuestCString(pat_va, 1024);
            }
            cpu.regs[0] = start_find(exec, pat, out_va, wide);
            return true;
        });
    }
    for (const char* fn2 : {"FindNextFileA", "FindNextFileW"}) {
        const bool wide = (std::strcmp(fn2, "FindNextFileW") == 0);
        RegisterImportHandler(fn2, [wide, find_searches, write_find_data](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t h = 0, out_va = 0;
            if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, out_va)) return false;
            auto it = find_searches->find(h);
            if (it == find_searches->end() || it->second.index >= it->second.entries.size()) {
                SetLastError(18u); // ERROR_NO_MORE_FILES
                cpu.regs[0] = 0u;
                return true;
            }
            write_find_data(exec, out_va, it->second.entries[it->second.index], wide);
            ++it->second.index;
            SetLastError(0u);
            cpu.regs[0] = 1u;
            return true;
        });
    }
    RegisterImportHandler("FindClose", [find_searches](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false;
        find_searches->erase(h);
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("GetCurrentDirectoryA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sz = 0, buf = 0; if (!exec.Pop32(cpu, sz) || !exec.Pop32(cpu, buf)) return false;
        const char kCur[] = "C:\\Program Files\\The Sims 2\\EP9\\TSBin";
        const uint32_t len = static_cast<uint32_t>(sizeof(kCur) - 1);
        if (buf && sz > len) exec.WriteGuestBytes(buf, kCur, len + 1);
        cpu.regs[0] = (sz > len) ? len : (len + 1); return true;
    });
    RegisterImportHandler("GetCurrentDirectoryW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sz = 0, buf = 0; if (!exec.Pop32(cpu, sz) || !exec.Pop32(cpu, buf)) return false;
        const char kCur[] = "C:\\Program Files\\The Sims 2\\EP9\\TSBin";
        const uint32_t len = static_cast<uint32_t>(sizeof(kCur) - 1);
        if (buf && sz > len) {
            std::vector<uint16_t> w(len + 1, 0);
            for (uint32_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(kCur[i]);
            exec.WriteGuestBytes(buf, w.data(), w.size() * 2u);
        }
        cpu.regs[0] = (sz > len) ? len : (len + 1); return true;
    });
    for (const char* scd1 : {"SetCurrentDirectoryA", "SetCurrentDirectoryW"}) {
        RegisterImportHandler(scd1, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 1u; return true;
        });
    }
    RegisterImportHandler("GetFullPathNameA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t fn = 0, sz = 0, buf = 0, part = 0;
        if (!exec.Pop32(cpu, fn) || !exec.Pop32(cpu, sz) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, part)) return false;
        std::string s = fn ? exec.ReadGuestCString(fn, 4096) : "";
        if (buf && sz > s.size()) exec.WriteGuestBytes(buf, s.c_str(), s.size() + 1);
        if (part) exec.WriteGuestU32(part, 0u);
        cpu.regs[0] = static_cast<uint32_t>((sz > s.size()) ? s.size() : (s.size() + 1));
        return true;
    });
    RegisterImportHandler("GetFullPathNameW", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t fn = 0, sz = 0, buf = 0, part = 0;
        if (!exec.Pop32(cpu, fn) || !exec.Pop32(cpu, sz) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, part)) return false;
        std::vector<uint16_t> w;
        if (fn) {
            for (uint32_t i = 0; i < 4096; ++i) {
                uint16_t ch = 0;
                if (!exec.ReadGuestBytes(fn + i * 2, &ch, 2) || ch == 0) break;
                w.push_back(ch);
            }
        }
        const uint32_t len = static_cast<uint32_t>(w.size());
        w.push_back(0);
        if (buf && sz > len) exec.WriteGuestBytes(buf, w.data(), w.size() * 2u);
        if (part) exec.WriteGuestU32(part, 0u);
        cpu.regs[0] = (sz > len) ? len : (len + 1);
        return true;
    });
    for (const char* lpa3 : {"GetLongPathNameA", "GetShortPathNameA"}) {
        RegisterImportHandler(lpa3, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t src = 0, dst = 0, sz = 0;
            if (!exec.Pop32(cpu, src) || !exec.Pop32(cpu, dst) || !exec.Pop32(cpu, sz)) return false;
            std::string s = src ? exec.ReadGuestCString(src, 4096) : "";
            if (dst && sz > s.size()) exec.WriteGuestBytes(dst, s.c_str(), s.size() + 1);
            cpu.regs[0] = static_cast<uint32_t>((sz > s.size()) ? s.size() : (s.size() + 1));
            return true;
        });
    }
    for (const char* lpw3 : {"GetLongPathNameW", "GetShortPathNameW"}) {
        RegisterImportHandler(lpw3, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t src = 0, dst = 0, sz = 0;
            if (!exec.Pop32(cpu, src) || !exec.Pop32(cpu, dst) || !exec.Pop32(cpu, sz)) return false;
            std::vector<uint16_t> w;
            if (src) {
                for (uint32_t i = 0; i < 4096; ++i) {
                    uint16_t ch = 0;
                    if (!exec.ReadGuestBytes(src + i * 2, &ch, 2) || ch == 0) break;
                    w.push_back(ch);
                }
            }
            const uint32_t len = static_cast<uint32_t>(w.size());
            w.push_back(0);
            if (dst && sz > len) exec.WriteGuestBytes(dst, w.data(), w.size() * 2u);
            cpu.regs[0] = (sz > len) ? len : (len + 1);
            return true;
        });
    }
    for (const char* df4 : {"GetDiskFreeSpaceExA", "GetDiskFreeSpaceExW"}) {
        RegisterImportHandler(df4, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t path = 0, avail = 0, total = 0, freeb = 0;
            if (!exec.Pop32(cpu, path) || !exec.Pop32(cpu, avail) || !exec.Pop32(cpu, total) || !exec.Pop32(cpu, freeb)) return false;
            (void)path;
            const uint64_t bytes50gb = 50ull * 1024ull * 1024ull * 1024ull;
            for (uint32_t ptr : {avail, total, freeb}) {
                if (ptr) { exec.WriteGuestBytes(ptr, &bytes50gb, 8); }
            }
            cpu.regs[0] = 1u; return true;
        });
    }
    for (const char* dt1 : {"GetDriveTypeA", "GetDriveTypeW"}) {
        RegisterImportHandler(dt1, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 3u; return true;
        });
    }
    RegisterImportHandler("GetLogicalDrives", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0x04u; return true; // C:
    });
    // GetVolumeInformation(root, volName, volNameSize, serial*, maxComponentLen*, flags*, fsName, fsNameSize):
    // an NTFS volume, as the game checks it (0x750ba0, 0x7ad2d0 compare the file system with "NTFS").
    // Every output pointer may be NULL; a string buffer that is too small fails with
    // ERROR_BAD_LENGTH and writes nothing. Sizes are in characters (W) or bytes (A).
    for (bool wide : {false, true}) {
        RegisterImportHandler(wide ? "GetVolumeInformationW" : "GetVolumeInformationA",
                              [wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a[8]{};
            for (uint32_t& v : a) if (!exec.Pop32(cpu, v)) return false;
            const char* vol = "The Sims 2";
            const char* fs_name = "NTFS";
            auto fits = [&](uint32_t buf, uint32_t cap, const char* str) {
                return !buf || cap >= static_cast<uint32_t>(std::strlen(str)) + 1u;
            };
            if (!fits(a[1], a[2], vol) || !fits(a[6], a[7], fs_name)) {
                SetLastError(24u); // ERROR_BAD_LENGTH
                cpu.regs[0] = 0u;
                return true;
            }
            auto put = [&](uint32_t buf, const char* str) {
                if (!buf) return;
                const size_t n = std::strlen(str) + 1u;
                if (wide) {
                    std::vector<uint16_t> w(n);
                    for (size_t i = 0; i < n; ++i) w[i] = static_cast<uint8_t>(str[i]);
                    exec.WriteGuestBytes(buf, w.data(), n * 2u);
                } else {
                    exec.WriteGuestBytes(buf, str, n);
                }
            };
            put(a[1], vol);
            if (a[3]) exec.WriteGuestU32(a[3], 0x5C1A2B3Du);  // volume serial number
            if (a[4]) exec.WriteGuestU32(a[4], 255u);          // maximum component length
            // CASE_SENSITIVE_SEARCH | CASE_PRESERVED_NAMES | UNICODE_ON_DISK | PERSISTENT_ACLS | FILE_COMPRESSION |
            // VOLUME_QUOTAS | SUPPORTS_SPARSE_FILES | SUPPORTS_REPARSE_POINTS | SUPPORTS_OBJECT_IDS | SUPPORTS_ENCRYPTION ...
            if (a[5]) exec.WriteGuestU32(a[5], 0x03E706FFu);
            put(a[6], fs_name);
            SetLastError(0u);
            cpu.regs[0] = 1u;
            return true;
        });
    }

    // NLS / Locales
    auto write_wstr_n = [](X86HybridExecutor& exec, uint32_t dst, uint32_t cap, const char* ascii) -> uint32_t {
        const uint32_t len = static_cast<uint32_t>(std::strlen(ascii));
        if (dst && cap >= len + 1u) {
            std::vector<uint16_t> w(len + 1u, 0);
            for (uint32_t i = 0; i < len; ++i) w[i] = static_cast<uint8_t>(ascii[i]);
            exec.WriteGuestBytes(dst, w.data(), w.size() * 2u);
        }
        return len + 1u;
    };
    auto write_astr_n = [](X86HybridExecutor& exec, uint32_t dst, uint32_t cap, const char* ascii) -> uint32_t {
        const uint32_t len = static_cast<uint32_t>(std::strlen(ascii));
        if (dst && cap >= len + 1u) {
            exec.WriteGuestBytes(dst, ascii, len + 1u);
        }
        return len + 1u;
    };
    // en-US guest locale (win32kbd::LocaleInfoString); LCTYPEs it does not model keep "en-US".
    auto locale_str_for_type = [](uint32_t lctype) -> std::string {
        std::string s = win32kbd::LocaleInfoString(lctype);
        return s.empty() ? std::string("en-US") : s;
    };
    // GetUserDefaultLocaleName / GetSystemDefaultLocaleName / LCIDToLocaleName / LocaleNameToLCID / GetLocaleInfoEx live in
    // x86_shims_locale.cpp (locale_data, following SetGuestLcid).
    // LOCALE_RETURN_NUMBER (0x20000000): the numeric value goes into the buffer as a DWORD.
    constexpr uint32_t kLocaleReturnNumber = 0x20000000u;
    RegisterImportHandler("GetLocaleInfoA", [write_astr_n, locale_str_for_type](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t loc = 0, lctype = 0, buf = 0, cch = 0;
        if (!exec.Pop32(cpu, loc) || !exec.Pop32(cpu, lctype) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, cch)) return false;
        (void)loc;
        const std::string value = locale_str_for_type(lctype);
        if (lctype & kLocaleReturnNumber) {
            if (buf && cch >= 4u) exec.WriteGuestU32(buf, static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10)));
            cpu.regs[0] = 4u;
            return true;
        }
        cpu.regs[0] = write_astr_n(exec, buf, cch, value.c_str());
        return true;
    });
    for (const char* liw4 : {"GetLocaleInfoW"}) {
        RegisterImportHandler(liw4, [write_wstr_n, locale_str_for_type](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t loc = 0, lctype = 0, buf = 0, cch = 0;
            if (!exec.Pop32(cpu, loc) || !exec.Pop32(cpu, lctype) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, cch)) return false;
            (void)loc;
            const std::string value = locale_str_for_type(lctype);
            if (lctype & kLocaleReturnNumber) {
                if (buf && cch >= 2u) exec.WriteGuestU32(buf, static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10)));
                cpu.regs[0] = 2u;
                return true;
            }
            cpu.regs[0] = write_wstr_n(exec, buf, cch, value.c_str());
            return true;
        });
    }
    auto cmp_guest_str = [](X86HybridExecutor& exec, uint32_t s1, uint32_t n1, uint32_t s2, uint32_t n2, uint32_t flags, bool wide) -> uint32_t {
        auto read_vec = [&](uint32_t va, uint32_t cnt) {
            std::vector<uint16_t> out;
            if (!va) return out;
            for (uint32_t i = 0; cnt == 0xFFFFFFFFu || i < cnt; ++i) {
                if (wide) {
                    uint16_t ch = 0;
                    if (!exec.ReadGuestBytes(va + i * 2u, &ch, 2)) break;
                    if (cnt == 0xFFFFFFFFu && ch == 0) break;
                    out.push_back(ch);
                } else {
                    uint8_t ch = 0;
                    if (!exec.ReadGuestBytes(va + i, &ch, 1)) break;
                    if (cnt == 0xFFFFFFFFu && ch == 0) break;
                    out.push_back(ch);
                }
            }
            return out;
        };
        auto a = read_vec(s1, n1);
        auto b = read_vec(s2, n2);
        const bool nocase = (flags & 1u) != 0;
        const size_t n = std::min(a.size(), b.size());
        for (size_t i = 0; i < n; ++i) {
            uint16_t ca = a[i], cb = b[i];
            if (nocase) {
                if (ca >= 'A' && ca <= 'Z') ca += 32u;
                if (cb >= 'A' && cb <= 'Z') cb += 32u;
            }
            if (ca < cb) return 1u; // CSTR_LESS_THAN
            if (ca > cb) return 3u; // CSTR_GREATER_THAN
        }
        if (a.size() < b.size()) return 1u;
        if (a.size() > b.size()) return 3u;
        return 2u; // CSTR_EQUAL
    };
    RegisterImportHandler("CompareStringA", [cmp_guest_str](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t loc = 0, flags = 0, s1 = 0, n1 = 0, s2 = 0, n2 = 0;
        if (!exec.Pop32(cpu, loc) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, s1) ||
            !exec.Pop32(cpu, n1) || !exec.Pop32(cpu, s2) || !exec.Pop32(cpu, n2)) return false;
        (void)loc; cpu.regs[0] = cmp_guest_str(exec, s1, n1, s2, n2, flags, false); return true;
    });
    RegisterImportHandler("CompareStringW", [cmp_guest_str](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t loc = 0, flags = 0, s1 = 0, n1 = 0, s2 = 0, n2 = 0;
        if (!exec.Pop32(cpu, loc) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, s1) ||
            !exec.Pop32(cpu, n1) || !exec.Pop32(cpu, s2) || !exec.Pop32(cpu, n2)) return false;
        (void)loc; cpu.regs[0] = cmp_guest_str(exec, s1, n1, s2, n2, flags, true); return true;
    });
    RegisterImportHandler("CompareStringEx", [cmp_guest_str](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t loc = 0, flags = 0, s1 = 0, n1 = 0, s2 = 0, n2 = 0, d = 0;
        if (!exec.Pop32(cpu, loc) || !exec.Pop32(cpu, flags) || !exec.Pop32(cpu, s1) ||
            !exec.Pop32(cpu, n1) || !exec.Pop32(cpu, s2) || !exec.Pop32(cpu, n2)) return false;
        for (int i = 0; i < 3; ++i) { if (!exec.Pop32(cpu, d)) return false; }
        (void)loc; cpu.regs[0] = cmp_guest_str(exec, s1, n1, s2, n2, flags, true); return true;
    });
    RegisterImportHandler("IsValidLocale", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t loc = 0, flags = 0; if (!exec.Pop32(cpu, loc) || !exec.Pop32(cpu, flags)) return false;
        (void)loc; (void)flags; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("IsValidLocaleName", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t p = 0; if (!exec.Pop32(cpu, p)) return false; (void)p; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetThreadLocale", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = GetGuestLcid(); return true;
    });
    RegisterImportHandler("SetThreadLocale", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t loc = 0; if (!exec.Pop32(cpu, loc)) return false; (void)loc; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GetDateFormatA", [write_astr_n](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0, c = 0, d = 0, buf = 0, cch = 0;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
            !exec.Pop32(cpu, d) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, cch)) return false;
        (void)a; (void)b; (void)c; (void)d;
        cpu.regs[0] = write_astr_n(exec, buf, cch, "2026-11-27"); return true;
    });
    RegisterImportHandler("GetDateFormatW", [write_wstr_n](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0, c = 0, d = 0, buf = 0, cch = 0;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
            !exec.Pop32(cpu, d) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, cch)) return false;
        (void)a; (void)b; (void)c; (void)d;
        cpu.regs[0] = write_wstr_n(exec, buf, cch, "2026-11-27"); return true;
    });
    RegisterImportHandler("GetDateFormatEx", [write_wstr_n](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0, c = 0, d = 0, buf = 0, cch = 0, cal = 0;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
            !exec.Pop32(cpu, d) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, cch) || !exec.Pop32(cpu, cal)) return false;
        (void)a; (void)b; (void)c; (void)d; (void)cal;
        cpu.regs[0] = write_wstr_n(exec, buf, cch, "2026-11-27"); return true;
    });
    RegisterImportHandler("GetTimeFormatA", [write_astr_n](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t a = 0, b = 0, c = 0, d = 0, buf = 0, cch = 0;
        if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
            !exec.Pop32(cpu, d) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, cch)) return false;
        (void)a; (void)b; (void)c; (void)d;
        cpu.regs[0] = write_astr_n(exec, buf, cch, "13:00:00"); return true;
    });
    for (const char* tfw6 : {"GetTimeFormatW", "GetTimeFormatEx"}) {
        RegisterImportHandler(tfw6, [write_wstr_n](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t a = 0, b = 0, c = 0, d = 0, buf = 0, cch = 0;
            if (!exec.Pop32(cpu, a) || !exec.Pop32(cpu, b) || !exec.Pop32(cpu, c) ||
                !exec.Pop32(cpu, d) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, cch)) return false;
            (void)a; (void)b; (void)c; (void)d;
            cpu.regs[0] = write_wstr_n(exec, buf, cch, "13:00:00"); return true;
        });
    }

    // CriticalSection / Wait Registration / Tick64 / MemoryStatusEx
    RegisterImportHandler("SetCriticalSectionSpinCount", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t cs = 0, sp = 0; if (!exec.Pop32(cpu, cs) || !exec.Pop32(cpu, sp)) return false;
        (void)cs; cpu.regs[0] = sp ? sp : 4000u; return true;
    });
    RegisterImportHandler("GetTickCount64", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        const uint64_t ticks = 10000ull + exec.VirtualMicros() / 1000ull;
        cpu.regs[0] = static_cast<uint32_t>(ticks & 0xFFFFFFFFu);
        cpu.regs[2] = static_cast<uint32_t>(ticks >> 32);
        return true;
    });
    RegisterImportHandler("RegisterWaitForSingleObject", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ph = 0, d = 0;
        if (!exec.Pop32(cpu, ph)) return false;
        for (int i = 0; i < 5; ++i) { if (!exec.Pop32(cpu, d)) return false; }
        if (ph) exec.WriteGuestU32(ph, 0x280u);
        cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("UnregisterWait", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0; if (!exec.Pop32(cpu, h)) return false; (void)h; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("UnregisterWaitEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0, ev = 0; if (!exec.Pop32(cpu, h) || !exec.Pop32(cpu, ev)) return false;
        (void)h; (void)ev; cpu.regs[0] = 1u; return true;
    });
    RegisterImportHandler("GlobalMemoryStatusEx", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t buf = 0; if (!exec.Pop32(cpu, buf)) return false;
        if (buf) {
            std::vector<uint8_t> mse(64, 0);
            uint32_t dwLen = 64u, dwLoad = 25u;
            uint64_t physTotal = 4095ull * 1024ull * 1024ull;
            uint64_t physAvail = 3072ull * 1024ull * 1024ull;
            uint64_t virtTotal = 2048ull * 1024ull * 1024ull;
            uint64_t virtAvail = 1536ull * 1024ull * 1024ull;
            std::memcpy(mse.data() + 0, &dwLen, 4);
            std::memcpy(mse.data() + 4, &dwLoad, 4);
            std::memcpy(mse.data() + 8, &physTotal, 8);
            std::memcpy(mse.data() + 16, &physAvail, 8);
            std::memcpy(mse.data() + 24, &physTotal, 8);
            std::memcpy(mse.data() + 32, &physAvail, 8);
            std::memcpy(mse.data() + 40, &virtTotal, 8);
            std::memcpy(mse.data() + 48, &virtAvail, 8);
            exec.WriteGuestBytes(buf, mse.data(), mse.size());
        }
        cpu.regs[0] = 1u; return true;
    });

    // AppPolicy & WinRT / Thread Exit
    for (const char* ap2 : {"AppPolicyGetThreadInitializationType",
                            "AppPolicyGetProcessTerminationMethod",
                            "AppPolicyGetShowUserGenericDialog",
                            "AppPolicyGetWindowingModel",
                            "AppPolicyGetMediaFoundationPlayback"}) {
        RegisterImportHandler(ap2, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t tok = 0, pol = 0;
            if (!exec.Pop32(cpu, tok) || !exec.Pop32(cpu, pol)) return false;
            (void)tok; if (pol) exec.WriteGuestU32(pol, 0u);
            cpu.regs[0] = 0u; return true; // ERROR_SUCCESS
        });
    }
    RegisterImportHandler("RoInitialize", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t t = 0; if (!exec.Pop32(cpu, t)) return false; (void)t; cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("RoUninitialize", [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
        cpu.regs[0] = 0u; return true;
    });
    RegisterImportHandler("FreeLibraryAndExitThread", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t mod = 0, code = 0;
        if (!exec.Pop32(cpu, mod) || !exec.Pop32(cpu, code)) return false;
        (void)mod; cpu.regs[0] = code; cpu.eip = kReturnSentinel; return true;
    });
    for (const char* ern : {"EnumResourceNamesA", "EnumResourceNamesW"}) {
        RegisterImportHandler(ern, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t hmod = 0, lptype = 0, lpcb = 0, lparam = 0;
            if (!exec.Pop32(cpu, hmod) || !exec.Pop32(cpu, lptype) ||
                !exec.Pop32(cpu, lpcb) || !exec.Pop32(cpu, lparam)) return false;
            (void)hmod; (void)lptype; (void)lpcb; (void)lparam;
            cpu.regs[0] = 0u;
            return true;
        });
    }
    RegisterImportHandler("SetThreadExecutionState", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t flags = 0;
        if (!exec.Pop32(cpu, flags)) return false;
        (void)flags;
        cpu.regs[0] = 0x80000000u; // ES_CONTINUOUS
        return true;
    });
    // NVCPL.dll (NVIDIA control panel API). __cdecl: the game does `add esp, 8` after
    // the call (Sims2EP9 0x1087b16), so do NOT pop arguments. Report FALSE ("not
    // available") so the game takes its generic GPU path.
    for (const char* nv : {"NvCplGetDataInt", "NvCplSetDataInt"}) {
        RegisterImportHandler(nv, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            (void)exec;
            cpu.regs[0] = 0u; // FALSE
            return true;
        });
    }
    RegisterImportHandler("QueueUserAPC",[](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t pfn = 0, hthread = 0, data = 0;
        if (!exec.Pop32(cpu, pfn) || !exec.Pop32(cpu, hthread) || !exec.Pop32(cpu, data)) return false;
        // Runs later inside the target thread's next alertable wait (SleepEx/Wait*Ex with
        // bAlertable). EA's GZ threads queue an empty APC just to wake an alertable SleepEx.
        cpu.regs[0] = exec.QueueGuestApc(hthread, pfn, data) ? 1u : 0u;
        return true;
    });
    RegisterImportHandler("InterlockedIncrement", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr = 0;
        if (!exec.Pop32(cpu, ptr)) return false;
        uint32_t v = 0;
        if (ptr && exec.ReadGuestU32(ptr, v)) {
            v += 1u;
            exec.WriteGuestU32(ptr, v);
        }
        cpu.regs[0] = v;
        return true;
    });
    RegisterImportHandler("InterlockedDecrement", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr = 0;
        if (!exec.Pop32(cpu, ptr)) return false;
        uint32_t v = 0;
        if (ptr && exec.ReadGuestU32(ptr, v)) {
            v -= 1u;
            exec.WriteGuestU32(ptr, v);
        }
        cpu.regs[0] = v;
        return true;
    });
    RegisterImportHandler("InterlockedExchange", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr = 0, val = 0;
        if (!exec.Pop32(cpu, ptr) || !exec.Pop32(cpu, val)) return false;
        uint32_t old = 0;
        if (ptr && exec.ReadGuestU32(ptr, old)) {
            exec.WriteGuestU32(ptr, val);
        }
        cpu.regs[0] = old;
        return true;
    });
    RegisterImportHandler("InterlockedExchangeAdd", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ptr = 0, val = 0;
        if (!exec.Pop32(cpu, ptr) || !exec.Pop32(cpu, val)) return false;
        uint32_t old = 0;
        if (ptr && exec.ReadGuestU32(ptr, old)) {
            exec.WriteGuestU32(ptr, old + val);
        }
        cpu.regs[0] = old;
        return true;
    });
    RegisterImportHandler("InterlockedCompareExchange", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t dst = 0, exch = 0, cmp = 0;
        if (!exec.Pop32(cpu, dst) || !exec.Pop32(cpu, exch) || !exec.Pop32(cpu, cmp)) return false;
        uint32_t orig = 0;
        if (dst && exec.ReadGuestU32(dst, orig) && orig == cmp) {
            exec.WriteGuestU32(dst, exch);
        }
        cpu.regs[0] = orig;
        return true;
    });
    RegisterImportHandler("GetProcessMemoryInfo", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t hproc = 0, pps = 0, cb = 0;
        if (!exec.Pop32(cpu, hproc) || !exec.Pop32(cpu, pps) || !exec.Pop32(cpu, cb)) return false;
        (void)hproc;
        if (pps && cb >= 40u) {
            std::vector<uint8_t> zeros(cb, 0);
            exec.WriteGuestBytes(pps, zeros.data(), cb);
            exec.WriteGuestU32(pps + 0u, cb);
            exec.WriteGuestU32(pps + 8u, 64u * 1024u * 1024u);  // PeakWorkingSetSize
            exec.WriteGuestU32(pps + 12u, 64u * 1024u * 1024u); // WorkingSetSize
        }
        cpu.regs[0] = 1u;
        return true;
    });
    for (const char* ft_copy : {"FileTimeToLocalFileTime", "LocalFileTimeToFileTime"}) {
        RegisterImportHandler(ft_copy, [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t src = 0, dst = 0;
            if (!exec.Pop32(cpu, src) || !exec.Pop32(cpu, dst)) return false;
            uint64_t val = 0x01DB000000000000ull;
            if (src) exec.ReadGuestBytes(src, &val, 8);
            if (dst) exec.WriteGuestBytes(dst, &val, 8);
            cpu.regs[0] = 1u;
            return true;
        });
    }
    RegisterImportHandler("CompareFileTime", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ft1 = 0, ft2 = 0;
        if (!exec.Pop32(cpu, ft1) || !exec.Pop32(cpu, ft2)) return false;
        uint64_t v1 = 0, v2 = 0;
        if (ft1) exec.ReadGuestBytes(ft1, &v1, 8);
        if (ft2) exec.ReadGuestBytes(ft2, &v2, 8);
        cpu.regs[0] = (v1 < v2) ? 0xFFFFFFFFu : ((v1 > v2) ? 1u : 0u);
        return true;
    });
    RegisterImportHandler("FileTimeToSystemTime", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t ft = 0, st_va = 0;
        if (!exec.Pop32(cpu, ft) || !exec.Pop32(cpu, st_va)) return false;
        (void)ft;
        if (st_va) {
            const uint16_t st[8] = {2026, 1, 4, 1, 12, 0, 0, 0};
            exec.WriteGuestBytes(st_va, st, sizeof(st));
        }
        cpu.regs[0] = 1u;
        return true;
    });
    RegisterImportHandler("SystemTimeToFileTime", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t st_va = 0, ft = 0;
        if (!exec.Pop32(cpu, st_va) || !exec.Pop32(cpu, ft)) return false;
        (void)st_va;
        if (ft) {
            const uint64_t val = 0x01DB000000000000ull;
            exec.WriteGuestBytes(ft, &val, 8);
        }
        cpu.regs[0] = 1u;
        return true;
    });
    for (const char* gcn : {"GetComputerNameA", "GetComputerNameW"}) {
        const bool wide = (std::strcmp(gcn, "GetComputerNameW") == 0);
        RegisterImportHandler(gcn, [wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t buf_va = 0, sz_va = 0;
            if (!exec.Pop32(cpu, buf_va) || !exec.Pop32(cpu, sz_va)) return false;
            const char name[] = "MACKY-MAC";
            const uint32_t len = 9u;
            uint32_t cap = 0;
            if (sz_va) exec.ReadGuestU32(sz_va, cap);
            if (!buf_va || cap <= len) {
                if (sz_va) exec.WriteGuestU32(sz_va, len + 1u);
                cpu.regs[0] = 0u;
                return true;
            }
            if (!wide) {
                exec.WriteGuestBytes(buf_va, name, len + 1u);
            } else {
                uint16_t wname[10]{};
                for (uint32_t i = 0; i <= len; ++i) wname[i] = static_cast<unsigned char>(name[i]);
                exec.WriteGuestBytes(buf_va, wname, sizeof(wname));
            }
            if (sz_va) exec.WriteGuestU32(sz_va, len);
            cpu.regs[0] = 1u;
            return true;
        });
    }
}

// ---- Win32 x86 SEH ----------------------------------------------------------------------------
// Layouts and dispatch follow winnt.h and ntdll's RtlDispatchException / RtlUnwind for x86
// (ReactOS sdk/lib/rtl/i386/except.c, rtl/except.c; kernel32 RaiseException):
//  - RaiseException clamps NumberParameters to EXCEPTION_MAXIMUM_PARAMETERS (15), keeps only
//    EXCEPTION_NONCONTINUABLE in the flags and sets ExceptionAddress to RaiseException itself.
//  - Search pass: handler(ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext)
//    for each node from fs:[0]; ExceptionContinueExecution -> NtContinue(CONTEXT),
//    ExceptionContinueSearch -> next node, chain end (0xFFFFFFFF) -> unhandled.
//  - RtlUnwind: same walk with EXCEPTION_UNWINDING (| EXCEPTION_EXIT_UNWIND for TargetFrame 0),
//    each node unlinked after its handler; at TargetFrame it returns to its caller with every
//    register as captured and EAX = ReturnValue. TargetIp is ignored on x86, as in ntdll.
// MSVC's __CxxFrameHandler / _except_handler3 never return to RaiseException when they catch:
// they call RtlUnwind, run the catch block and jump to the continuation. The CallGuest frame of
// that RaiseException is then dropped by the guest-call trampoline, and lifted native frames
// below the continuation by LiftedAbandon (seh_watch_lifted_).
namespace {
constexpr uint32_t kSehChainEnd = 0xFFFFFFFFu;
constexpr uint32_t kSehTebBase = 0x7FFDE000u; // fs: base; NtTib.ExceptionList at fs:[0]
constexpr uint32_t kExceptionNoncontinuable = 0x01u;
constexpr uint32_t kExceptionUnwinding = 0x02u;
constexpr uint32_t kExceptionExitUnwind = 0x04u;
constexpr uint32_t kExceptionNestedCall = 0x10u;
constexpr uint32_t kStatusUnwind = 0xC0000027u;
constexpr uint32_t kExceptionMaximumParameters = 15u;
constexpr uint32_t kContextFull = 0x00010007u; // CONTEXT_i386 | CONTROL | INTEGER | SEGMENTS
// CONTEXT (x86) offsets
constexpr uint32_t kCtxSegGs = 0x8Cu, kCtxSegFs = 0x90u, kCtxSegEs = 0x94u, kCtxSegDs = 0x98u;
constexpr uint32_t kCtxEdi = 0x9Cu, kCtxEsi = 0xA0u, kCtxEbx = 0xA4u, kCtxEdx = 0xA8u, kCtxEcx = 0xACu, kCtxEax = 0xB0u;
constexpr uint32_t kCtxEbp = 0xB4u, kCtxEip = 0xB8u, kCtxSegCs = 0xBCu, kCtxEFlags = 0xC0u, kCtxEsp = 0xC4u, kCtxSegSs = 0xC8u;
constexpr uint32_t kContextSize = 0x2CCu;
constexpr uint32_t kExceptionRecordSize = 0x50u;
// Dispatch block below the caller's ESP: CONTEXT, EXCEPTION_RECORD, DispatcherContext, sentinel.
constexpr uint32_t kSehRecordOff = 0x2D0u;
constexpr uint32_t kSehDispatcherOff = 0x320u;
constexpr uint32_t kSehSentinelOff = 0x324u; // 12-byte EXCEPTION_REGISTRATION_RECORD + Establisher
constexpr uint32_t kSehBlockSize = 0x340u;
constexpr uint32_t kMaxSehDepth = 4096u;

uint32_t PackEflags(const HybridCpuState& cpu) { // as PUSHFD
    return 0x00000202u | (cpu.cf ? 1u : 0u) | (cpu.pf ? 4u : 0u) | (cpu.af ? 0x10u : 0u) | (cpu.zf ? 0x40u : 0u) |
           (cpu.sf ? 0x80u : 0u) | (cpu.df ? 0x400u : 0u) | (cpu.of ? 0x800u : 0u) | cpu.eflags_extra;
}

void UnpackEflags(HybridCpuState& cpu, uint32_t f) { // as POPFD
    cpu.cf = (f & 1u) != 0;
    cpu.pf = (f & 4u) != 0;
    cpu.af = (f & 0x10u) != 0;
    cpu.zf = (f & 0x40u) != 0;
    cpu.sf = (f & 0x80u) != 0;
    cpu.df = (f & 0x400u) != 0;
    cpu.of = (f & 0x800u) != 0;
    cpu.eflags_extra = f & 0x00240000u;
}

// CONTEXT_FULL of `cpu` resuming at eip/esp. Segment selectors as 32-bit Windows sets them.
void WriteSehContext(X86HybridExecutor& exec, uint32_t va, const HybridCpuState& cpu, uint32_t eip, uint32_t esp) {
    std::vector<uint8_t> zeros(kContextSize, 0);
    exec.WriteGuestBytes(va, zeros.data(), zeros.size());
    exec.WriteGuestU32(va, kContextFull);
    exec.WriteGuestU32(va + kCtxSegGs, 0u);
    exec.WriteGuestU32(va + kCtxSegFs, 0x3Bu);
    exec.WriteGuestU32(va + kCtxSegEs, 0x23u);
    exec.WriteGuestU32(va + kCtxSegDs, 0x23u);
    exec.WriteGuestU32(va + kCtxEdi, cpu.regs[7]);
    exec.WriteGuestU32(va + kCtxEsi, cpu.regs[6]);
    exec.WriteGuestU32(va + kCtxEbx, cpu.regs[3]);
    exec.WriteGuestU32(va + kCtxEdx, cpu.regs[2]);
    exec.WriteGuestU32(va + kCtxEcx, cpu.regs[1]);
    exec.WriteGuestU32(va + kCtxEax, cpu.regs[0]);
    exec.WriteGuestU32(va + kCtxEbp, cpu.regs[5]);
    exec.WriteGuestU32(va + kCtxEip, eip);
    exec.WriteGuestU32(va + kCtxSegCs, 0x1Bu);
    exec.WriteGuestU32(va + kCtxEFlags, PackEflags(cpu));
    exec.WriteGuestU32(va + kCtxEsp, esp);
    exec.WriteGuestU32(va + kCtxSegSs, 0x23u);
}

std::string Hex32(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", v);
    return buf;
}

// MSVC C++ throw (0xE06D7363, params: magic, object, ThrowInfo): thrown type names and the
// object's first words, for the log.
void LogCxxThrow(X86HybridExecutor& exec, uint32_t args_ptr, uint32_t ret_va) {
    uint32_t obj = 0, tinfo = 0, cta = 0, n = 0;
    exec.ReadGuestU32(args_ptr + 4, obj);
    exec.ReadGuestU32(args_ptr + 8, tinfo);
    if (tinfo && exec.ReadGuestU32(tinfo + 12, cta) && cta && exec.ReadGuestU32(cta, n)) {
        for (uint32_t i = 0; i < n && i < 6; ++i) {
            uint32_t ct = 0, td = 0;
            if (!exec.ReadGuestU32(cta + 4 + 4 * i, ct) || !exec.ReadGuestU32(ct + 4, td)) break;
            std::fprintf(stderr, "  [throw] type[%u]=%s\n", i, exec.ReadGuestCString(td + 8).c_str());
        }
    }
    uint32_t w0 = 0, w1 = 0, w2 = 0;
    exec.ReadGuestU32(obj, w0); exec.ReadGuestU32(obj + 4, w1); exec.ReadGuestU32(obj + 8, w2);
    std::fprintf(stderr, "  [throw] obj=0x%08x words=%08x %08x %08x ret=0x%08x\n", obj, w0, w1, w2, ret_va);
    if (w1) std::fprintf(stderr, "  [throw] str@w1='%s'\n", exec.ReadGuestCString(w1).substr(0, 120).c_str());
}
void UnlinkSehSentinel(X86HybridExecutor& exec, uint32_t sentinel) {
    if (!sentinel) return;
    uint32_t prev = 0, cur = kSehChainEnd;
    if (!exec.ReadGuestU32(kSehTebBase, cur)) return;
    for (uint32_t steps = 0; steps < kMaxSehDepth && cur != kSehChainEnd && cur != 0; ++steps) {
        uint32_t next = kSehChainEnd;
        if (!exec.ReadGuestU32(cur, next)) return;
        if (cur == sentinel) {
            exec.WriteGuestU32(prev ? prev : kSehTebBase, next);
            return;
        }
        prev = cur;
        cur = next;
    }
}
} // namespace

void X86HybridExecutor::SehFail(const std::string& why) {
    seh_fail_msg_ = why;
    CallGuest(seh_fail_tramp_, {}); // the trampoline's handler fails: the run ends with this error
}

void X86HybridExecutor::SehResume(HybridCpuState& cpu, const SehWalk& w) {
    // NtContinue: every register from the CONTEXT (a handler may have edited it).
    const uint32_t c = w.context;
    uint32_t v = 0, eip = w.ret_va;
    auto rd = [&](uint32_t off) { v = 0; ReadGuestU32(c + off, v); return v; };
    cpu.regs[7] = rd(kCtxEdi);
    cpu.regs[6] = rd(kCtxEsi);
    cpu.regs[3] = rd(kCtxEbx);
    cpu.regs[2] = rd(kCtxEdx);
    cpu.regs[1] = rd(kCtxEcx);
    cpu.regs[0] = rd(kCtxEax);
    cpu.regs[5] = rd(kCtxEbp);
    eip = rd(kCtxEip);
    UnpackEflags(cpu, rd(kCtxEFlags));
    cpu.regs[4] = rd(kCtxEsp);
    if (eip != w.ret_va) {
        override_return_va_ = eip; // the import "returns" there instead
        if (!lifted_frames_.empty()) seh_watch_lifted_ = true;
    }
}

void X86HybridExecutor::SehStep(HybridCpuState& cpu, const SehWalk& w, uint32_t node) {
    uint32_t code = 0;
    ReadGuestU32(w.record, code);
    if (w.unwind) {
        if (node == 0) {
            SehFail("SEH node 0x00000000 is invalid during RtlUnwind (code " + Hex32(code) + ")");
            return;
        }
        if (node == w.target_frame) { // reached (or 0xFFFFFFFF: everything unwound)
            SehResume(cpu, w);
            return;
        }
        if (node == kSehChainEnd) {
            SehFail("RtlUnwind: TargetFrame " + Hex32(w.target_frame) + " is not in the SEH chain (code " + Hex32(code) + ")");
            return;
        }
        if (w.target_frame != 0 && w.target_frame < node) {
            SehFail("RtlUnwind: TargetFrame " + Hex32(w.target_frame) + " is below SEH node " + Hex32(node) +
                    " (STATUS_INVALID_UNWIND_TARGET)");
            return;
        }
    } else if (node == kSehChainEnd || node == 0) {
        uint32_t flags = 0;
        ReadGuestU32(w.record + 4, flags);
        SehFail("Unhandled Win32 exception " + Hex32(code) + " flags=" + Hex32(flags) + " raised at " +
                Hex32(w.ret_va) + ": no SEH handler in the fs:[0] chain took it");
        return;
    }
    if (w.visited && (!w.visited->insert(node).second || w.visited->size() > kMaxSehDepth)) {
        SehFail("SEH chain cycle or overflow at node " + Hex32(node) + " (code " + Hex32(code) + ")");
        return;
    }
    uint32_t handler = 0;
    if ((node & 3u) != 0 || !ReadGuestU32(node + 4u, handler) || handler == 0) {
        SehFail("SEH node " + Hex32(node) + " is invalid (code " + Hex32(code) + ")");
        return;
    }
    // Install an ntdll-style sentinel frame around the guest handler (RtlpExecuteHandler2):
    // MSVC's _UnwindNestedFrames saves fs:[0] before RtlUnwind and re-links it around TargetFrame
    // while the catch block runs. Without this sentinel, fs:[0] is a game node that gets linked
    // onto itself on nested C++ exceptions.
    if (w.sentinel) {
        uint32_t head = kSehChainEnd;
        ReadGuestU32(kSehTebBase, head);
        WriteGuestU32(w.sentinel + 0u, head);
        WriteGuestU32(w.sentinel + 4u, w.unwind ? seh_collided_tramp_ : seh_nested_tramp_);
        WriteGuestU32(w.sentinel + 8u, node);
        WriteGuestU32(kSehTebBase, w.sentinel);
    }
    WriteGuestU32(w.dispatcher, 0u);
    CallGuest(handler, {w.record, node, w.context, w.dispatcher}, [w, node](HybridCpuState& c, X86HybridExecutor& e) {
        e.SehAfterHandler(c, w, node, c.regs[0]);
    });
}

void X86HybridExecutor::SehAfterHandler(HybridCpuState& cpu, SehWalk w, uint32_t node, uint32_t disposition) {
    UnlinkSehSentinel(*this, w.sentinel);
    uint32_t flags = 0, next = kSehChainEnd;
    ReadGuestU32(w.record + 4, flags);
    if (!w.unwind) {
        if (w.nested_frame == node) {
            flags &= ~kExceptionNestedCall;
            WriteGuestU32(w.record + 4u, flags);
            w.nested_frame = 0;
        }
        switch (disposition) {
        case 0: // ExceptionContinueExecution
            if (flags & kExceptionNoncontinuable) {
                SehFail("SEH handler at node " + Hex32(node) + " continued a noncontinuable exception (STATUS_NONCONTINUABLE_EXCEPTION)");
                return;
            }
            SehResume(cpu, w);
            return;
        case 2: { // ExceptionNestedException: sentinel frame from an outer search pass
            flags |= kExceptionNestedCall;
            WriteGuestU32(w.record + 4u, flags);
            uint32_t nested_est = 0;
            ReadGuestU32(w.dispatcher, nested_est);
            if (nested_est > w.nested_frame) w.nested_frame = nested_est;
            [[fallthrough]];
        }
        case 1: // ExceptionContinueSearch
            ReadGuestU32(node, next);
            if (next != kSehChainEnd && next != 0 && IsInGuestStack(node) && IsInGuestStack(next) && next <= node) {
                SehFail("SEH chain out of order: node " + Hex32(node) + " -> " + Hex32(next) + " (STATUS_BAD_STACK)");
                return;
            }
            SehStep(cpu, w, next);
            return;
        default:
            SehFail("SEH handler at node " + Hex32(node) + " returned disposition " + Hex32(disposition) + " (STATUS_INVALID_DISPOSITION)");
            return;
        }
    }
    uint32_t frame = node;
    if (disposition == 3u) { // ExceptionCollidedUnwind: go on from the frame the other unwind reached
        ReadGuestU32(w.dispatcher, frame);
    } else if (disposition != 1u) {
        SehFail("SEH unwind handler at node " + Hex32(node) + " returned disposition " + Hex32(disposition) + " (STATUS_INVALID_DISPOSITION)");
        return;
    }
    ReadGuestU32(frame, next);
    WriteGuestU32(kSehTebBase, next); // RtlpUnlinkHandler: fs:[0] = frame->Next
    if (next != kSehChainEnd && next != 0 && IsInGuestStack(frame) && IsInGuestStack(next) && next <= frame) {
        SehFail("SEH unwind chain out of order: node " + Hex32(frame) + " -> " + Hex32(next) + " (STATUS_BAD_STACK)");
        return;
    }
    SehStep(cpu, w, next);
}

void X86HybridExecutor::RegisterSehShims() {
    seh_fail_tramp_ = RegisterSyntheticTrampoline("__macky_seh_unhandled", [](HybridCpuState&, X86HybridExecutor& exec) -> bool {
        std::fprintf(stderr, "[x86 SEH] %s\n", exec.seh_fail_msg_.c_str());
        return false;
    });
    // ntdll!RtlpExceptionHandler: nested search sentinel (ExceptionNestedException, *disp = establisher).
    seh_nested_tramp_ = RegisterSyntheticTrampoline("__macky_seh_nested", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t rec = 0, frame = 0, disp = 0;
        if (!exec.ReadGuestU32(cpu.regs[4] + 0u, rec) || !exec.ReadGuestU32(cpu.regs[4] + 4u, frame) ||
            !exec.ReadGuestU32(cpu.regs[4] + 12u, disp))
            return false;
        uint32_t flags = 0;
        exec.ReadGuestU32(rec + 4u, flags);
        if (flags & (kExceptionUnwinding | kExceptionExitUnwind)) {
            cpu.regs[0] = 1u; // ExceptionContinueSearch during RtlUnwind
            return true;
        }
        uint32_t establisher = 0;
        exec.ReadGuestU32(frame + 8u, establisher);
        if (disp) exec.WriteGuestU32(disp, establisher);
        cpu.regs[0] = 2u; // ExceptionNestedException
        return true;
    });
    // ntdll!RtlpUnwindHandler: collided unwind sentinel (ExceptionCollidedUnwind, *disp = establisher).
    seh_collided_tramp_ = RegisterSyntheticTrampoline("__macky_seh_collided", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t rec = 0, frame = 0, disp = 0;
        if (!exec.ReadGuestU32(cpu.regs[4] + 0u, rec) || !exec.ReadGuestU32(cpu.regs[4] + 4u, frame) ||
            !exec.ReadGuestU32(cpu.regs[4] + 12u, disp))
            return false;
        uint32_t flags = 0;
        exec.ReadGuestU32(rec + 4u, flags);
        if (!(flags & (kExceptionUnwinding | kExceptionExitUnwind))) {
            cpu.regs[0] = 1u; // ExceptionContinueSearch during normal exception dispatch
            return true;
        }
        uint32_t establisher = 0;
        exec.ReadGuestU32(frame + 8u, establisher);
        if (disp) exec.WriteGuestU32(disp, establisher);
        cpu.regs[0] = 3u; // ExceptionCollidedUnwind
        return true;
    });

    // RaiseException(code, flags, nargs, args): ExceptionRecord and CONTEXT below the caller's
    // stack, then the search pass from fs:[0]. ExceptionContinueExecution returns to the caller.
    RegisterImportHandler("RaiseException", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t code = 0, flags = 0, nargs = 0, args_ptr = 0;
        if (!exec.Pop32(cpu, code) || !exec.Pop32(cpu, flags) ||
            !exec.Pop32(cpu, nargs) || !exec.Pop32(cpu, args_ptr)) return false;
        const uint32_t ret_va = exec.ImportReturnAddress();
        if (code != 0x406D1388u) { // MS_VC_EXCEPTION (SetThreadName) is raised on every thread start
            std::fprintf(stderr, "[x86 RaiseException] code=0x%08X flags=0x%X nargs=%u ret=0x%08x\n", code, flags, nargs, ret_va);
            if (code == 0xE06D7363u && nargs >= 3 && args_ptr) LogCxxThrow(exec, args_ptr, ret_va);
        }
        const uint32_t caller_esp = cpu.regs[4];
        const uint32_t base = (caller_esp - kSehBlockSize) & ~0xFu;
        SehWalk w;
        w.context = base;
        w.record = base + kSehRecordOff;
        w.dispatcher = base + kSehDispatcherOff;
        w.sentinel = base + kSehSentinelOff;
        w.ret_va = ret_va;
        w.visited = std::make_shared<std::unordered_set<uint32_t>>();
        WriteSehContext(exec, w.context, cpu, ret_va, caller_esp);
        std::vector<uint8_t> rec(kExceptionRecordSize, 0);
        const uint32_t n = args_ptr ? std::min(nargs, kExceptionMaximumParameters) : 0u;
        const uint32_t rflags = flags & kExceptionNoncontinuable;
        const uint32_t addr = cpu.eip; // RaiseException's own address, as kernel32 records it
        std::memcpy(rec.data() + 0x00, &code, 4);
        std::memcpy(rec.data() + 0x04, &rflags, 4);
        std::memcpy(rec.data() + 0x0C, &addr, 4);
        std::memcpy(rec.data() + 0x10, &n, 4);
        if (n) exec.ReadGuestBytes(args_ptr, rec.data() + 0x14, n * 4u);
        exec.WriteGuestBytes(w.record, rec.data(), rec.size());
        cpu.regs[4] = base; // handlers run below the dispatch block
        uint32_t head = kSehChainEnd;
        exec.ReadGuestU32(kSehTebBase, head);
        exec.SehStep(cpu, w, head);
        return true;
    });

    // RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue): unwind pass down to
    // TargetFrame (exclusive), then back to the caller with EAX = ReturnValue.
    RegisterImportHandler("RtlUnwind", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t target = 0, target_ip = 0, rec = 0, retval = 0;
        if (!exec.Pop32(cpu, target) || !exec.Pop32(cpu, target_ip) ||
            !exec.Pop32(cpu, rec) || !exec.Pop32(cpu, retval)) return false;
        (void)target_ip;
        const uint32_t ret_va = exec.ImportReturnAddress();
        const uint32_t caller_esp = cpu.regs[4];
        const uint32_t base = (caller_esp - kSehBlockSize) & ~0xFu;
        SehWalk w;
        w.unwind = true;
        w.context = base;
        w.dispatcher = base + kSehDispatcherOff;
        w.sentinel = base + kSehSentinelOff;
        w.target_frame = target;
        w.ret_va = ret_va;
        w.visited = std::make_shared<std::unordered_set<uint32_t>>();
        HybridCpuState snap = cpu;
        snap.regs[0] = retval;
        WriteSehContext(exec, w.context, snap, ret_va, caller_esp);
        if (rec == 0) { // STATUS_UNWIND record of its own
            rec = base + kSehRecordOff;
            std::vector<uint8_t> r(kExceptionRecordSize, 0);
            std::memcpy(r.data() + 0x00, &kStatusUnwind, 4);
            std::memcpy(r.data() + 0x0C, &ret_va, 4);
            exec.WriteGuestBytes(rec, r.data(), r.size());
        }
        uint32_t flags = 0;
        exec.ReadGuestU32(rec + 4, flags);
        flags |= kExceptionUnwinding;
        if (target == 0) flags |= kExceptionExitUnwind;
        exec.WriteGuestU32(rec + 4, flags); // in the caller's record, as ntdll does
        w.record = rec;
        cpu.regs[4] = base;
        uint32_t head = kSehChainEnd;
        exec.ReadGuestU32(kSehTebBase, head);
        exec.SehStep(cpu, w, head);
        return true;
    });
}

// RemoveDirectory{A,W}(path): the VFS one (only empty folders; ERROR_DIR_NOT_EMPTY,
// ERROR_FILE_NOT_FOUND, ERROR_DIRECTORY). Was an always-TRUE stub in x86_shims_kernel_misc.cpp.
void X86HybridExecutor::RegisterFileMutationShims() {
    for (const char* name : {"RemoveDirectoryA", "RemoveDirectoryW"}) {
        const bool wide = name[15] == 'W';
        RegisterImportHandler(name, [wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t path_va = 0;
            if (!exec.Pop32(cpu, path_va)) return false;
            const std::string p = !path_va ? std::string() : wide ? ReadGuestWideUtf8(exec, path_va) : exec.ReadGuestCString(path_va, 1024);
            cpu.regs[0] = static_cast<uint32_t>(RemoveDirectoryA(p.c_str()));
            if (TraceFiles()) std::fprintf(stderr, "[file] RemoveDirectory '%s' -> %u (err %u)\n", p.c_str(), cpu.regs[0], GetLastError());
            return true;
        });
    }
}

// Find{First,Next,Close}ChangeNotification. On Windows the handle is a waitable object that is
// signaled only when the watched folder changes, and FindNextChangeNotification re-arms it.
// Nothing outside the guest writes its folders, so here it is a manual-reset event from the
// sync table that never fires: WaitFor*Objects(INFINITE) on it blocks like on Windows.
// The old stub in x86_shims_kernel_misc.cpp returned a handle unknown to the sync table, which
// the waits treat as signaled. Sims2EP9 0x7c0086/0x7c00b8 (folder watcher thread): every wait
// returned WAIT_OBJECT_0 at once and each pass posted a "folder changed" message (0x7bfea0 ->
// new 0x2c + string copy 0x406ede), filling 1.97 GB of guest heap by step ~82.6B.
// Must run after RegisterSyncShims: it creates the event through the CreateEventA handler.
void X86HybridExecutor::RegisterChangeNotificationShims() {
    for (const char* name : {"FindFirstChangeNotificationA", "FindFirstChangeNotificationW"}) {
        const bool wide = name[27] == 'W';
        RegisterImportHandler(name, [wide](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
            uint32_t path_va = 0, subtree = 0, filter = 0;
            if (!exec.Pop32(cpu, path_va) || !exec.Pop32(cpu, subtree) || !exec.Pop32(cpu, filter)) return false;
            const std::string p = !path_va ? std::string() : wide ? ReadGuestWideUtf8(exec, path_va) : exec.ReadGuestCString(path_va, 1024);
            const DWORD attrs = p.empty() ? 0xFFFFFFFFu : GetFileAttributesA(p.c_str());
            if (attrs == 0xFFFFFFFFu || (attrs & 0x10u) == 0) { // not an existing folder
                SetLastError(attrs == 0xFFFFFFFFu ? 3u : 267u); // ERROR_PATH_NOT_FOUND / ERROR_DIRECTORY
                cpu.regs[0] = 0xFFFFFFFFu;                       // INVALID_HANDLE_VALUE
            } else {
                auto it = exec.import_handlers_.find("CreateEventA");
                // CreateEventA(lpEventAttributes=NULL, bManualReset=TRUE, bInitialState=FALSE, lpName=NULL)
                if (it == exec.import_handlers_.end() || !exec.Push32(cpu, 0u) || !exec.Push32(cpu, 0u) ||
                    !exec.Push32(cpu, 1u) || !exec.Push32(cpu, 0u) || !it->second(cpu, exec))
                    return false;
                SetLastError(0u);
            }
            if (TraceFiles())
                std::fprintf(stderr, "[file] FindFirstChangeNotification '%s' subtree=%u filter=0x%x -> 0x%08x\n", p.c_str(), subtree,
                             filter, cpu.regs[0]);
            return true;
        });
    }
    // Re-arm: the event was never signaled, so it stays unsignaled.
    RegisterImportHandler("FindNextChangeNotification", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t h = 0;
        if (!exec.Pop32(cpu, h)) return false;
        const bool ok = IsSyncHandle(h);
        if (!ok) SetLastError(6u); // ERROR_INVALID_HANDLE
        cpu.regs[0] = ok ? 1u : 0u;
        return true;
    });
    RegisterImportHandler("FindCloseChangeNotification", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        auto it = exec.import_handlers_.find("CloseHandle"); // same argument, same result
        return it != exec.import_handlers_.end() && it->second(cpu, exec);
    });
}

void UnlinkSehSentinel(X86HybridExecutor& exec, uint32_t sentinel) {
    if (!sentinel) return;
    uint32_t prev = 0, cur = kSehChainEnd;
    if (!exec.ReadGuestU32(kSehTebBase, cur)) return;
    for (uint32_t steps = 0; steps < kMaxSehDepth && cur != kSehChainEnd && cur != 0; ++steps) {
        uint32_t next = kSehChainEnd;
        if (!exec.ReadGuestU32(cur, next)) return;
        if (cur == sentinel) {
            exec.WriteGuestU32(prev ? prev : kSehTebBase, next);
            return;
        }
        prev = cur;
        cur = next;
    }
}
} // namespace macky
