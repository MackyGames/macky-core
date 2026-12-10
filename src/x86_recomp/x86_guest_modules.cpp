// Guest modules of the x86 executor: the LoadLibrary / GetModuleHandle / GetProcAddress family, the
// loader of the game's own DLLs (real PE32 files mapped from disk: relocations, imports, TLS,
// DllMain) and host-implemented DLLs (RegisterHostModule: a guest image with a PE header and an
// export table whose stubs jump to host handlers, e.g. steamclient.dll over steam_bridge).
//
// What Windows does and this file follows (docs/sintomas.md, row on `LoadLibrary` of a DLL the game ships):
//  - A DLL maps at its preferred ImageBase when that range is free; otherwise anywhere, with the
//    .reloc HIGHLOW fixups applied (a DLL without .reloc that cannot go home fails to load).
//  - Imports bind before anything runs; static imports of the exe load before its entry point and
//    their initializers run first (TLS callbacks, then DllMain(DLL_PROCESS_ATTACH)), dependencies first.
//  - GetModuleHandle never loads: a module nobody loaded is NULL + ERROR_MOD_NOT_FOUND.
//  - GetProcAddress on a real module resolves its export table (names, ordinals, forwarders).
#include "macky/win32_vfs.hpp"
#include "macky/x86_hybrid.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <unordered_set>

namespace macky {

namespace {

constexpr uint32_t kReturnSentinel = 0xDEAD0000u; // same value as x86_hybrid.cpp (ExitProcess)
constexpr uint32_t kDllProcessAttach = 1u;
constexpr uint32_t kErrorModNotFound = 126u;
constexpr uint32_t kErrorProcNotFound = 127u;
constexpr uint32_t kErrorDllInitFailed = 1114u;

bool LogOnce(const std::string& key) {
    static std::mutex mu;
    static std::unordered_set<std::string> seen;
    std::lock_guard<std::mutex> lock(mu);
    return seen.insert(key).second;
}

bool TraceModules() {
    static const bool on = [] { const char* v = std::getenv("MACKY_TRACE_MODULES"); return v && *v && *v != '0'; }();
    return on;
}

std::string ReadWide(X86HybridExecutor& exec, uint32_t va, uint32_t max_chars = 1024) {
    std::string out;
    if (!va) return out;
    for (uint32_t i = 0; i < max_chars; ++i) {
        uint16_t ch = 0;
        if (!exec.ReadGuestBytes(va + i * 2u, &ch, 2) || ch == 0) break;
        if (ch < 0x80u) {
            out.push_back(static_cast<char>(ch));
        } else if (ch < 0x800u) {
            out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
            out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        }
    }
    return out;
}

// System DLLs macky-core answers for (shims registered by function name). The index fixes the
// synthetic HMODULE: kSystemModuleBase + index * 64 KB, so kernel32 keeps the old 0x7E000000.
// Anything not here, not imported by the exe, not a guest module and not the exe itself does not
// exist: LoadLibrary gives NULL + ERROR_MOD_NOT_FOUND, as Windows does for a missing DLL (tarzan-mac
// probes glide2x.dll and must fall back to Direct3D/DirectDraw instead of calling a dead trampoline).
// nvcpl stays: sims2-mac loads NVCPL.dll and calls NvCplGetDataInt through its shim.
constexpr uint32_t kSystemModuleBase = 0x7E000000u;
constexpr uint32_t kSystemModuleStride = 0x00010000u;
constexpr uint32_t kSystemModuleSlots = 0x100u; // up to the trampoline range at 0x7F000000
const char* const kKnownSystemModules[] = {
    "kernel32", "kernelbase", "ntdll", "user32", "gdi32", "advapi32", "shell32", "shlwapi",
    "ole32", "oleaut32", "comctl32", "comdlg32", "imm32", "version", "winmm", "msacm32",
    "dsound", "d3d9", "d3d8", "ddraw", "dinput", "dinput8", "dxgi", "opengl32", "glu32",
    "ws2_32", "wsock32", "iphlpapi", "wininet", "bcrypt", "crypt32", "rpcrt4", "secur32",
    "setupapi", "avifil32", "msvfw32", "psapi", "dbghelp", "msvcrt", "ucrtbase", "uxtheme",
    "dwmapi", "powrprof", "winspool.drv", "nvcpl",
};
constexpr size_t kKnownSystemModuleCount = sizeof(kKnownSystemModules) / sizeof(kKnownSystemModules[0]);
static_assert(kKnownSystemModuleCount < kSystemModuleSlots, "synthetic HMODULE range overflow");

uint32_t KnownSystemModuleHandle(const std::string& base) {
    if (base.empty()) return 0u;
    for (size_t i = 0; i < kKnownSystemModuleCount; ++i) {
        if (base == kKnownSystemModules[i]) return kSystemModuleBase + static_cast<uint32_t>(i) * kSystemModuleStride;
    }
    // API sets (api-ms-win-crt-runtime-l1-1-0, ...) forward to ucrtbase/kernelbase.
    if (base.rfind("api-ms-win-", 0) == 0 || base.rfind("ext-ms-win-", 0) == 0) {
        return KnownSystemModuleHandle(base.find("-crt-") != std::string::npos ? "ucrtbase" : "kernelbase");
    }
    return 0u;
}

const char* KnownSystemModuleName(uint32_t handle) {
    if (handle < kSystemModuleBase || (handle - kSystemModuleBase) % kSystemModuleStride != 0) return nullptr;
    const uint32_t idx = (handle - kSystemModuleBase) / kSystemModuleStride;
    return idx < kKnownSystemModuleCount ? kKnownSystemModules[idx] : nullptr;
}

// A DLL in the exe's import table is already loaded on Windows, so LoadLibrary of it succeeds
// even without a shim list entry (e.g. a game's own binkw32.dll). Without game DLL loading those get
// handles after the system list, stable per name for the process.
uint32_t ImportedModuleHandle(const std::string& base) {
    static std::mutex mu;
    static std::unordered_map<std::string, uint32_t> handles;
    std::lock_guard<std::mutex> lock(mu);
    auto it = handles.find(base);
    if (it != handles.end()) return it->second;
    const uint32_t idx = static_cast<uint32_t>(kKnownSystemModuleCount + handles.size());
    if (idx >= kSystemModuleSlots) return kSystemModuleBase; // out of slots: share kernel32's handle
    const uint32_t h = kSystemModuleBase + idx * kSystemModuleStride;
    handles.emplace(base, h);
    return h;
}

bool HostFileIsRegular(const std::string& path) {
    struct stat st{};
    return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool IsAbsoluteGuestPath(const std::string& p) {
    return (p.size() >= 2 && p[1] == ':') || (!p.empty() && (p[0] == '\\' || p[0] == '/'));
}

std::string GuestDirOf(const std::string& win_path) {
    const size_t slash = win_path.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : win_path.substr(0, slash);
}

bool HasExtension(const std::string& name) {
    const size_t slash = name.find_last_of("\\/");
    const size_t dot = name.find_last_of('.');
    return dot != std::string::npos && (slash == std::string::npos || dot > slash);
}

} // namespace

std::string X86HybridExecutor::NormalizeModuleName(std::string name) {
    const size_t slash = name.find_last_of("\\/");
    if (slash != std::string::npos) name.erase(0, slash + 1);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.pop_back();
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".dll") == 0) name.erase(name.size() - 4);
    return name;
}

const X86HybridExecutor::GuestModule* X86HybridExecutor::FindGuestModule(const std::string& name_or_path) const {
    auto it = guest_modules_.find(NormalizeModuleName(name_or_path));
    return it == guest_modules_.end() ? nullptr : &it->second;
}

const X86HybridExecutor::GuestModule* X86HybridExecutor::GuestModuleAt(uint32_t va) const {
    for (const auto& [name, m] : guest_modules_) {
        if (va >= m.base && va - m.base < m.size) return &m;
    }
    return nullptr;
}

uint32_t X86HybridExecutor::TrampolineForName(const std::string& name) {
    for (const auto& [va, fn] : trampoline_to_func_) {
        if (fn == name) return va;
    }
    const uint32_t va = next_synth_tramp_;
    next_synth_tramp_ += 4u;
    MapTrampoline(va, name);
    return va;
}

uint32_t X86HybridExecutor::GuestModuleExport(uint32_t base, const std::string& name, uint16_t ordinal) {
    GuestModule* mod = nullptr;
    for (auto& [n, m] : guest_modules_) {
        if (m.base == base) { mod = &m; break; }
    }
    if (!mod) return 0u;
    if (name.empty()) {
        auto it = mod->ordinals.find(ordinal);
        return it == mod->ordinals.end() ? 0u : it->second;
    }
    if (auto it = mod->exports.find(name); it != mod->exports.end()) return it->second;
    auto fwd = mod->forwarders.find(name);
    if (fwd == mod->forwarders.end()) return 0u;
    // "KERNEL32.HeapAlloc": a guest module's export, or the shim of that name.
    const size_t dot = fwd->second.find('.');
    if (dot == std::string::npos) return 0u;
    const std::string target_dll = NormalizeModuleName(fwd->second.substr(0, dot));
    const std::string target_fn = fwd->second.substr(dot + 1);
    if (const GuestModule* t = FindGuestModule(target_dll); t && t->base != base) return GuestModuleExport(t->base, target_fn);
    return TrampolineForName(target_fn);
}

uint32_t X86HybridExecutor::MapImageRange(uint32_t preferred, uint32_t size) {
    const uint32_t n = (size + 0xFFFFu) & ~0xFFFFu;
    auto overlaps = [](uint64_t a, uint64_t an, uint64_t b, uint64_t bn) { return a < b + bn && b < a + an; };
    if (preferred != 0 && (preferred & 0xFFFFu) == 0 && preferred >= kNullGuardEnd &&
        static_cast<uint64_t>(preferred) + n <= GuestMemory::kSpan) {
        const uint64_t lo = preferred, hi = static_cast<uint64_t>(preferred) + n;
        bool reserved = overlaps(lo, n, kTrampolineBase, kTrampolineSpan) || overlaps(lo, n, kTebBase, kTebSize) ||
                        overlaps(lo, n, kSystemModuleBase, kTrampolineBase - kSystemModuleBase) ||
                        overlaps(lo, n, 0xDEAD0000u, 0x00100000u);
        for (const auto& [name, m] : guest_modules_) reserved |= overlaps(lo, n, m.base, m.size);
        for (const auto& r : dynamic_regions_) reserved |= overlaps(lo, n, r.base, r.size);
        if (!reserved) {
            if (InVallocArena(lo, hi)) {
                if (VirtualClaimArena(preferred, n)) return preferred;
            } else if (lo >= main_lo_ && hi <= main_hi_) {
                // Inside the main window: only a range VirtualAlloc(NULL) still owns as free.
                auto it = valloc_free_.upper_bound(preferred);
                if (it != valloc_free_.begin()) {
                    --it;
                    if (it->first <= preferred && static_cast<uint64_t>(it->first) + it->second >= hi) {
                        VirtualClaim(preferred, n, true);
                        return preferred;
                    }
                }
            } else if (!overlaps(lo, n, main_lo_, main_hi_ - std::min<uint64_t>(main_lo_, main_hi_)) &&
                       !IsGuestRangeMapped(preferred, 1) && !IsGuestRangeMapped(static_cast<uint32_t>(hi - 1), 1)) {
                if (memory_.Commit(preferred, n)) {
                    dynamic_regions_.push_back({preferred, n});
                    return preferred;
                }
            }
        }
    }
    return VirtualReserve(n); // any free gap, as Windows relocates a DLL whose home is taken
}

std::string X86HybridExecutor::FindGameDllFile(const std::string& name_or_path) const {
    std::string name = name_or_path;
    if (!HasExtension(name)) name += ".dll";
    auto& vfs = Win32Vfs::Instance();
    if (IsAbsoluteGuestPath(name)) {
        const std::string host = vfs.ResolvePath(name);
        return HostFileIsRegular(host) ? host : std::string();
    }
    const std::string exe_dir = GuestDirOf(guest_module_path_);
    if (!exe_dir.empty()) {
        const std::string host = vfs.ResolvePath(exe_dir + "\\" + name);
        if (HostFileIsRegular(host)) return host;
    }
    return {};
}

uint32_t X86HybridExecutor::LoadGuestDll(const std::string& guest_path, std::string* error, bool initialize) {
    std::string host = FindGameDllFile(guest_path);
    if (host.empty()) {
        if (error) *error = "file not found: " + guest_path;
        return 0u;
    }
    std::string win = guest_path;
    if (!HasExtension(win)) win += ".dll";
    if (!IsAbsoluteGuestPath(win)) win = GuestDirOf(guest_module_path_) + "\\" + win;
    return LoadGuestDllInternal(win, host, error, 0, initialize);
}

uint32_t X86HybridExecutor::LoadGuestDllInternal(const std::string& guest_path, const std::string& host_path, std::string* error,
                                                 int depth, bool initialize) {
    const std::string key = NormalizeModuleName(guest_path);
    if (auto it = guest_modules_.find(key); it != guest_modules_.end()) {
        ++it->second.refs;
        return it->second.base;
    }
    auto fail = [&](const std::string& why) -> uint32_t {
        if (error) *error = guest_path + ": " + why;
        std::fprintf(stderr, "[x86 dll] %s: %s\n", guest_path.c_str(), why.c_str());
        return 0u;
    };
    if (depth > 16) return fail("import chain too deep");
    auto pe = std::make_unique<PeImage>();
    if (!pe->LoadFromFile(host_path)) return fail("not a PE32 i386 image");
    if (!pe->IsDll()) return fail("not a DLL (IMAGE_FILE_DLL clear)");
    const uint32_t size = pe->SizeOfImage();
    if (size == 0 || size > 0x10000000u) return fail("bad SizeOfImage");

    std::vector<uint32_t> relocs;
    const bool relocs_ok = pe->RelocationRvas(relocs);
    const uint32_t base = MapImageRange(pe->ImageBase(), size);
    if (base == 0) return fail("no guest address space for the image");
    if (base != pe->ImageBase() && (!relocs_ok || pe->DataDirectory(PeDir::BaseReloc).size == 0))
        return fail("preferred base taken and the image has no usable .reloc");

    // Headers, then each section's raw bytes (the rest of the range reads as zero).
    const uint32_t hdr = std::min<uint32_t>(pe->SizeOfHeaders() ? pe->SizeOfHeaders() : 0x1000u,
                                            static_cast<uint32_t>(pe->RawBytes().size()));
    if (!WriteGuestBytes(base, pe->RawBytes().data(), std::min<uint32_t>(hdr, size))) return fail("cannot write headers");
    for (const auto& sec : pe->Sections()) {
        const uint32_t n = std::min(sec.raw_size, sec.virtual_size ? std::max(sec.virtual_size, sec.raw_size) : sec.raw_size);
        if (n == 0) continue;
        if (static_cast<uint64_t>(sec.raw_offset) + n > pe->RawBytes().size() || static_cast<uint64_t>(sec.virtual_address) + n > size)
            return fail("section " + sec.name + " out of bounds");
        if (!WriteGuestBytes(base + sec.virtual_address, pe->RawBytes().data() + sec.raw_offset, n)) return fail("cannot write " + sec.name);
    }
    const uint32_t delta = base - pe->ImageBase();
    if (delta != 0) {
        for (uint32_t rva : relocs) {
            uint32_t v = 0;
            if (rva + 4u > size || !ReadGuestU32(base + rva, v)) return fail("relocation out of the image");
            WriteGuestU32(base + rva, v + delta);
        }
        uint32_t lfanew = 0;
        if (pe->RawBytes().size() >= 0x40) std::memcpy(&lfanew, pe->RawBytes().data() + 0x3C, 4);
        if (lfanew + 24u + 32u <= hdr) WriteGuestU32(base + lfanew + 24u + 28u, base); // OptionalHeader.ImageBase
    }

    GuestModule m;
    m.name = key;
    m.guest_path = guest_path;
    m.base = base;
    m.size = size;
    m.entry = pe->EntryPointRva() ? base + pe->EntryPointRva() : 0u;
    m.refs = 1;
    for (const auto& e : pe->Exports()) {
        if (!e.forwarder.empty()) {
            if (!e.name.empty()) m.forwarders[e.name] = e.forwarder;
            continue;
        }
        const uint32_t va = base + e.rva;
        if (!e.name.empty()) m.exports[e.name] = va;
        m.ordinals[e.ordinal] = va;
    }
    // Registered before its imports bind: an import cycle (A -> B -> A) sees A as loaded, as Windows does.
    guest_modules_[key] = m;

    // Imports: other guest DLLs by export, everything else through the shims (trampoline by name).
    for (const auto& imp : pe->Imports()) {
        const std::string dll = NormalizeModuleName(imp.dll_name);
        uint32_t target = 0;
        const GuestModule* dep = FindGuestModule(dll);
        if (!dep && game_dll_loading_ && KnownSystemModuleHandle(dll) == 0) {
            const std::string dep_host = FindGameDllFile(imp.dll_name);
            if (!dep_host.empty()) {
                std::string dep_err;
                if (LoadGuestDllInternal(GuestDirOf(guest_path) + "\\" + NormalizeModuleName(imp.dll_name) + ".dll", dep_host, &dep_err,
                                         depth + 1) == 0) {
                    guest_modules_.erase(key);
                    return fail("import " + imp.dll_name + ": " + dep_err);
                }
                dep = FindGuestModule(dll);
            }
        }
        if (dep) {
            target = imp.by_ordinal ? GuestModuleExport(dep->base, std::string(), imp.ordinal) : GuestModuleExport(dep->base, imp.function_name);
            if (target == 0) {
                guest_modules_.erase(key);
                return fail("import " + imp.dll_name + "!" + imp.function_name + " not exported");
            }
        } else {
            target = TrampolineForName(imp.function_name);
        }
        WriteGuestU32(base + imp.iat_rva, target);
    }

    // Implicit TLS (__declspec(thread)): an index of its own, a block for the running thread and every
    // thread created later (SpawnThread), and its callbacks before DllMain.
    GuestModule& stored = guest_modules_[key];
    const PeDataDirectory tls = pe->DataDirectory(PeDir::Tls);
    if (tls.rva != 0 && tls.size >= 24u) {
        const uint32_t tls_va = base + tls.rva;
        uint32_t start = 0, end = 0, idx_va = 0, cb_va = 0, zero_fill = 0;
        ReadGuestU32(tls_va + 0u, start);
        ReadGuestU32(tls_va + 4u, end);
        ReadGuestU32(tls_va + 8u, idx_va);
        ReadGuestU32(tls_va + 12u, cb_va);
        ReadGuestU32(tls_va + 16u, zero_fill);
        DllTls t;
        t.index = next_dll_tls_index_++;
        if (end > start && end - start < 0x01000000u) {
            t.init.resize(end - start);
            ReadGuestBytes(start, t.init.data(), t.init.size());
        }
        t.size = static_cast<uint32_t>(t.init.size()) + zero_fill;
        if (idx_va) WriteGuestU32(idx_va, t.index);
        uint32_t array = 0;
        ReadGuestU32(kTebBase + 0x2Cu, array);
        if (const uint32_t block = GuestAlloc(std::max<uint32_t>(t.size, 4u)); block && array) {
            if (!t.init.empty()) WriteGuestBytes(block, t.init.data(), t.init.size());
            WriteGuestU32(array + 4u * t.index, block);
        }
        dll_tls_.push_back(std::move(t));
        for (uint32_t i = 0; cb_va && i < 64; ++i) {
            uint32_t cb = 0;
            if (!ReadGuestU32(cb_va + 4u * i, cb) || cb == 0) break;
            stored.tls_callbacks.push_back(cb);
        }
    }
    if (initialize && (!stored.tls_callbacks.empty() || stored.entry)) pending_dll_inits_.push_back(base);
    if (TraceModules() || depth == 0)
        std::fprintf(stderr, "[x86 dll] %s -> 0x%08x (size 0x%x%s, %zu exports, %zu imports)\n", guest_path.c_str(), base, size,
                     delta ? ", relocated" : "", stored.exports.size(), pe->Imports().size());
    return base;
}

namespace {
// One module's initializers in order (TLS callbacks, then DllMain), each run with CallGuest from the
// previous one's completion; the last one continues with the next queued module.
struct DllInitRun {
    std::vector<uint32_t> calls;
    uint32_t entry = 0;
    uint32_t base = 0;
    std::string name;
    X86HybridExecutor::DllInitDone done;
};
void RunDllInitCall(X86HybridExecutor& exec, std::shared_ptr<DllInitRun> run, size_t i, HybridCpuState& cpu) {
    if (i == run->calls.size()) {
        exec.RunPendingDllInits(cpu, run->done);
        return;
    }
    exec.CallGuest(run->calls[i], {run->base, kDllProcessAttach, 0u}, [run, i](HybridCpuState& c, X86HybridExecutor& e) {
        if (run->calls[i] == run->entry && i + 1 == run->calls.size() && c.regs[0] == 0u) {
            std::fprintf(stderr, "[x86 dll] DllMain(%s, DLL_PROCESS_ATTACH) returned FALSE\n", run->name.c_str());
            e.CancelPendingDllInits();
            if (run->done) run->done(false, c, e);
            return;
        }
        RunDllInitCall(e, run, i + 1, c);
    });
}
} // namespace

void X86HybridExecutor::RunPendingDllInits(HybridCpuState& cpu, DllInitDone done) {
    if (pending_dll_inits_.empty()) {
        if (done) done(true, cpu, *this);
        return;
    }
    const uint32_t base = pending_dll_inits_.front();
    pending_dll_inits_.erase(pending_dll_inits_.begin());
    const GuestModule* m = nullptr;
    for (const auto& [n, mod] : guest_modules_) if (mod.base == base) m = &mod;
    if (!m) { RunPendingDllInits(cpu, std::move(done)); return; }
    auto run = std::make_shared<DllInitRun>();
    run->calls = m->tls_callbacks;
    run->entry = m->entry;
    if (m->entry) run->calls.push_back(m->entry);
    run->base = base;
    run->name = m->name;
    run->done = std::move(done);
    if (TraceModules()) std::fprintf(stderr, "[x86 dll] init %s (%zu calls)\n", run->name.c_str(), run->calls.size());
    RunDllInitCall(*this, run, 0, cpu);
}

bool X86HybridExecutor::BindStaticGameDlls(std::string* error) {
    if (!pe_) return false;
    bool ok = true;
    std::unordered_set<std::string> done;
    for (const auto& imp : pe_->Imports()) {
        const std::string dll = NormalizeModuleName(imp.dll_name);
        if (KnownSystemModuleHandle(dll) != 0 || done.count(dll)) continue;
        done.insert(dll);
        if (FindGameDllFile(imp.dll_name).empty()) continue; // not shipped: keeps its trampolines
        std::string err;
        if (LoadGuestDll(imp.dll_name, &err) == 0) {
            ok = false;
            if (error) *error = err;
        }
    }
    for (const auto& imp : pe_->Imports()) {
        const GuestModule* m = FindGuestModule(imp.dll_name);
        if (!m) continue;
        const uint32_t target = imp.by_ordinal ? GuestModuleExport(m->base, std::string(), imp.ordinal) : GuestModuleExport(m->base, imp.function_name);
        if (target) {
            WriteGuestU32(imp.iat_va, target);
        } else {
            ok = false;
            if (error) *error = imp.dll_name + "!" + imp.function_name + " not exported";
        }
    }
    return ok;
}

uint32_t X86HybridExecutor::RegisterHostModule(const std::string& guest_path,
                                               const std::vector<std::pair<std::string, ImportHandler>>& exports) {
    const std::string key = NormalizeModuleName(guest_path);
    if (auto it = guest_modules_.find(key); it != guest_modules_.end()) return it->second.base;
    // Layout: headers [0, 0x400), .text at 0x1000: one `jmp dword ptr [slot]` stub per export, the
    // slot table, then the export directory with its name strings.
    std::vector<std::pair<std::string, ImportHandler>> sorted = exports;
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    const uint32_t n = static_cast<uint32_t>(sorted.size());
    const uint32_t text_rva = 0x1000u;
    const uint32_t stubs_rva = text_rva;                    // 8 bytes each (6 used)
    const uint32_t slots_rva = stubs_rva + n * 8u;          // 4 bytes each
    const uint32_t expdir_rva = (slots_rva + n * 4u + 15u) & ~15u;
    const uint32_t funcs_rva = expdir_rva + 40u;
    const uint32_t names_rva = funcs_rva + n * 4u;
    const uint32_t ords_rva = names_rva + n * 4u;
    uint32_t str_rva = (ords_rva + n * 2u + 3u) & ~3u;
    const std::string file_name = guest_path.substr(guest_path.find_last_of("\\/") == std::string::npos ? 0 : guest_path.find_last_of("\\/") + 1);
    uint32_t strings_size = static_cast<uint32_t>(file_name.size()) + 1u;
    for (const auto& e : sorted) strings_size += static_cast<uint32_t>(e.first.size()) + 1u;
    const uint32_t text_size = str_rva + strings_size - text_rva;
    const uint32_t image_size = (text_rva + text_size + 0xFFFu) & ~0xFFFu;
    const uint32_t base = MapImageRange(0, image_size);
    if (base == 0) return 0u;

    std::vector<uint8_t> img(image_size, 0);
    auto put16 = [&](uint32_t off, uint16_t v) { std::memcpy(&img[off], &v, 2); };
    auto put32 = [&](uint32_t off, uint32_t v) { std::memcpy(&img[off], &v, 4); };
    put16(0x00, 0x5A4Du);          // MZ
    put32(0x3C, 0x40u);            // e_lfanew
    put32(0x40, 0x00004550u);      // "PE\0\0"
    put16(0x44, 0x014Cu);          // i386
    put16(0x46, 1u);               // one section
    put16(0x54, 0xE0u);            // SizeOfOptionalHeader
    put16(0x56, 0x2102u);          // EXECUTABLE_IMAGE | 32BIT_MACHINE | DLL
    const uint32_t opt = 0x58u;
    put16(opt + 0, 0x010Bu);       // PE32
    put32(opt + 4, text_size);     // SizeOfCode
    put32(opt + 20, text_rva);     // BaseOfCode
    put32(opt + 28, base);         // ImageBase
    put32(opt + 32, 0x1000u);      // SectionAlignment
    put32(opt + 36, 0x200u);       // FileAlignment
    put16(opt + 40, 5u);           // OS 5.1
    put16(opt + 42, 1u);
    put16(opt + 48, 5u);           // subsystem 5.1
    put16(opt + 50, 1u);
    put32(opt + 56, image_size);   // SizeOfImage
    put32(opt + 60, 0x400u);       // SizeOfHeaders
    put16(opt + 68, 2u);           // GUI
    put32(opt + 92, 16u);          // NumberOfRvaAndSizes
    put32(opt + 96, expdir_rva);   // export directory
    put32(opt + 100, str_rva + strings_size - expdir_rva);
    const uint32_t sh = opt + 0xE0u;
    std::memcpy(&img[sh], ".text", 5);
    put32(sh + 8, text_size);
    put32(sh + 12, text_rva);
    put32(sh + 16, (text_size + 0x1FFu) & ~0x1FFu);
    put32(sh + 20, 0x400u);
    put32(sh + 36, 0x60000020u);   // code, execute, read

    GuestModule m;
    m.name = key;
    m.guest_path = guest_path;
    m.base = base;
    m.size = image_size;
    m.host = true;
    m.refs = 0;
    const uint32_t name_rva = str_rva;
    std::memcpy(&img[str_rva], file_name.c_str(), file_name.size() + 1);
    str_rva += static_cast<uint32_t>(file_name.size()) + 1u;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& [fn, handler] = sorted[i];
        const uint32_t tramp = RegisterSyntheticTrampoline(file_name + "!" + fn, handler);
        const uint32_t stub = stubs_rva + i * 8u;
        img[stub] = 0xFF;          // jmp dword ptr [base + slot]
        img[stub + 1] = 0x25;
        put32(stub + 2, base + slots_rva + i * 4u);
        put32(slots_rva + i * 4u, tramp);
        put32(funcs_rva + i * 4u, stub);
        put32(names_rva + i * 4u, str_rva);
        put16(ords_rva + i * 2u, static_cast<uint16_t>(i));
        std::memcpy(&img[str_rva], fn.c_str(), fn.size() + 1);
        str_rva += static_cast<uint32_t>(fn.size()) + 1u;
        m.exports[fn] = base + stub;
        m.ordinals[static_cast<uint16_t>(i + 1u)] = base + stub;
    }
    put32(expdir_rva + 12, name_rva);
    put32(expdir_rva + 16, 1u);    // ordinal base
    put32(expdir_rva + 20, n);
    put32(expdir_rva + 24, n);
    put32(expdir_rva + 28, funcs_rva);
    put32(expdir_rva + 32, names_rva);
    put32(expdir_rva + 36, ords_rva);
    WriteGuestBytes(base, img.data(), img.size());
    guest_modules_[key] = std::move(m);
    if (TraceModules()) std::fprintf(stderr, "[x86 dll] host module %s -> 0x%08x (%u exports)\n", guest_path.c_str(), base, n);
    return base;
}

void X86HybridExecutor::RegisterModuleShims() {
    // HMODULE of a module the guest can see as loaded, 0 if none. for_load: LoadLibrary may map a
    // game DLL from disk (SetGameDllLoading) and counts a reference.
    auto resolve = [](X86HybridExecutor& exec, const std::string& raw, bool for_load) -> uint32_t {
        const std::string base = NormalizeModuleName(raw);
        if (base.empty()) return 0u;
        if (auto it = exec.guest_modules_.find(base); it != exec.guest_modules_.end()) {
            if (for_load) ++it->second.refs;
            return it->second.base;
        }
        if (base == NormalizeModuleName(exec.GuestModulePath())) return exec.ImageBase();
        if (const uint32_t h = KnownSystemModuleHandle(base)) return h;
        if (for_load && exec.game_dll_loading_ && !exec.FindGameDllFile(raw).empty()) {
            std::string err;
            if (const uint32_t h = exec.LoadGuestDll(raw, &err)) return h;
        }
        if (exec.pe_) {
            for (const auto& imp : exec.pe_->Imports()) {
                if (NormalizeModuleName(imp.dll_name) == base) return ImportedModuleHandle(base);
            }
        }
        return 0u;
    };

    auto load_library = [resolve](HybridCpuState& cpu, X86HybridExecutor& exec, const std::string& name) {
        cpu.regs[0] = resolve(exec, name, true);
        if (cpu.regs[0] == 0u) {
            if (LogOnce("dll:" + name))
                std::fprintf(stderr, "[x86 LoadLibrary] '%s' not found -> NULL (ERROR_MOD_NOT_FOUND, logged once)\n", name.c_str());
            SetLastError(kErrorModNotFound);
            return;
        }
        if (exec.HasPendingDllInits()) {
            const uint32_t h = cpu.regs[0];
            exec.RunPendingDllInits(cpu, [h](bool ok, HybridCpuState& c, X86HybridExecutor&) {
                c.regs[0] = ok ? h : 0u;
                if (!ok) SetLastError(kErrorDllInitFailed);
            });
        }
    };

    // GetModuleHandle never loads. NULL is the exe; a module nobody loaded is NULL +
    // ERROR_MOD_NOT_FOUND (the SteamStub DRM of Sims 2 Legacy asks for steamclient.dll at 0x100043e4
    // and takes the shared kernel32 handle it used to get as "Steam is already in this process").
    auto module_handle = [resolve](HybridCpuState& cpu, X86HybridExecutor& exec, uint32_t name_va, const std::string& name) {
        if (name_va == 0) {
            cpu.regs[0] = exec.ImageBase();
            return;
        }
        cpu.regs[0] = resolve(exec, name, false);
        if (cpu.regs[0] == 0u) {
            if (LogOnce("gmh:" + name))
                std::fprintf(stderr, "[x86 GetModuleHandle] '%s' not loaded -> NULL (ERROR_MOD_NOT_FOUND, logged once)\n", name.c_str());
            SetLastError(kErrorModNotFound);
        }
    };

    RegisterImportHandler("GetModuleHandleA", [module_handle](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t name_va = 0;
        if (!exec.Pop32(cpu, name_va)) return false;
        module_handle(cpu, exec, name_va, name_va ? exec.ReadGuestCString(name_va) : std::string());
        return true;
    });
    RegisterImportHandler("GetModuleHandleW", [module_handle](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t name_va = 0;
        if (!exec.Pop32(cpu, name_va)) return false;
        module_handle(cpu, exec, name_va, ReadWide(exec, name_va));
        return true;
    });

    // GetModuleHandleEx: by name like GetModuleHandle, or (FROM_ADDRESS, 0x4) the module whose image
    // holds the address. 0x10000000-0x11000000 keeps its old answer (a module mapped by hand there).
    auto module_handle_ex = [resolve](HybridCpuState& cpu, X86HybridExecutor& exec, uint32_t flags, uint32_t name_va, uint32_t out_mod,
                                      const std::string& name) {
        uint32_t mod = 0;
        if (name_va == 0) {
            mod = exec.ImageBase();
        } else if (flags & 0x00000004u) {
            if (name_va >= exec.ImageBase() && name_va - exec.ImageBase() < exec.ImageSize()) mod = exec.ImageBase();
            else if (const GuestModule* m = exec.GuestModuleAt(name_va)) mod = m->base;
            else if (name_va >= 0x10000000u && name_va < 0x11000000u) mod = 0x10000000u;
        } else {
            mod = resolve(exec, name, false);
            if (mod) {
                if (auto it = exec.guest_modules_.find(NormalizeModuleName(name)); it != exec.guest_modules_.end() && !(flags & 0x1u))
                    ++it->second.refs; // without GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT
            }
        }
        if (out_mod) exec.WriteGuestU32(out_mod, mod);
        if (mod == 0) SetLastError(kErrorModNotFound);
        cpu.regs[0] = mod != 0 ? 1u : 0u;
    };
    RegisterImportHandler("GetModuleHandleExA", [module_handle_ex](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t flags = 0, name_va = 0, out_mod = 0;
        if (!exec.Pop32(cpu, flags) || !exec.Pop32(cpu, name_va) || !exec.Pop32(cpu, out_mod)) return false;
        module_handle_ex(cpu, exec, flags, name_va, out_mod, (name_va && !(flags & 4u)) ? exec.ReadGuestCString(name_va) : std::string());
        return true;
    });
    RegisterImportHandler("GetModuleHandleExW", [module_handle_ex](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t flags = 0, name_va = 0, out_mod = 0;
        if (!exec.Pop32(cpu, flags) || !exec.Pop32(cpu, name_va) || !exec.Pop32(cpu, out_mod)) return false;
        module_handle_ex(cpu, exec, flags, name_va, out_mod, (name_va && !(flags & 4u)) ? ReadWide(exec, name_va) : std::string());
        return true;
    });

    RegisterImportHandler("LoadLibraryA", [load_library](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t name_va = 0;
        if (!exec.Pop32(cpu, name_va)) return false;
        load_library(cpu, exec, name_va ? exec.ReadGuestCString(name_va) : std::string());
        return true;
    });
    RegisterImportHandler("LoadLibraryW", [load_library](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t name_va = 0;
        if (!exec.Pop32(cpu, name_va)) return false;
        load_library(cpu, exec, ReadWide(exec, name_va));
        return true;
    });
    // LoadLibraryEx flags (search paths, LOAD_LIBRARY_AS_DATAFILE...) do not change which module it is.
    RegisterImportHandler("LoadLibraryExA", [load_library](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t name_va = 0, hfile = 0, flags = 0;
        if (!exec.Pop32(cpu, name_va) || !exec.Pop32(cpu, hfile) || !exec.Pop32(cpu, flags)) return false;
        (void)hfile; (void)flags;
        load_library(cpu, exec, name_va ? exec.ReadGuestCString(name_va) : std::string());
        return true;
    });
    RegisterImportHandler("LoadLibraryExW", [load_library](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t name_va = 0, hfile = 0, flags = 0;
        if (!exec.Pop32(cpu, name_va) || !exec.Pop32(cpu, hfile) || !exec.Pop32(cpu, flags)) return false;
        (void)hfile; (void)flags;
        load_library(cpu, exec, ReadWide(exec, name_va));
        return true;
    });
    // The image stays mapped (no DLL_PROCESS_DETACH): handed-out function pointers keep working.
    RegisterImportHandler("FreeLibrary", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t mod = 0;
        if (!exec.Pop32(cpu, mod)) return false;
        for (auto& [n, m] : exec.guest_modules_) if (m.base == mod && m.refs > 0) --m.refs;
        cpu.regs[0] = 1u;
        return true;
    });

    RegisterImportHandler("GetProcAddress", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t mod = 0, name_va = 0;
        if (!exec.Pop32(cpu, mod) || !exec.Pop32(cpu, name_va)) return false;
        const bool by_ordinal = name_va <= 0xFFFFu;
        const std::string fn = by_ordinal ? std::string() : exec.ReadGuestCString(name_va);
        // A guest module (real DLL or host-implemented): its own export table, as Windows resolves it.
        bool is_guest = false;
        for (const auto& [n, m] : exec.guest_modules_) is_guest |= (m.base == mod);
        if (is_guest) {
            cpu.regs[0] = exec.GuestModuleExport(mod, fn, static_cast<uint16_t>(by_ordinal ? name_va : 0u));
            if (cpu.regs[0] == 0u) {
                if (LogOnce("proc:" + std::to_string(mod) + ":" + fn))
                    std::fprintf(stderr, "[x86 GetProcAddress] 0x%08x!%s not exported -> NULL (logged once)\n", mod,
                                 by_ordinal ? ("#" + std::to_string(name_va)).c_str() : fn.c_str());
                SetLastError(kErrorProcNotFound);
            }
            return true;
        }
        // Shimmed modules: like Windows for a function the DLL lacks, NULL + ERROR_PROC_NOT_FOUND when
        // there is no shim, so the guest takes its fallback instead of calling a dead trampoline.
        if (fn.empty() || exec.import_handlers_.find(fn) == exec.import_handlers_.end()) {
            if (LogOnce("proc:" + (fn.empty() ? std::string("#ordinal") : fn)))
                std::fprintf(stderr, "[x86 GetProcAddress] '%s' not available -> NULL (logged once)\n", fn.empty() ? "#ordinal" : fn.c_str());
            SetLastError(kErrorProcNotFound);
            cpu.regs[0] = 0u;
            return true;
        }
        for (const auto& [va, name] : exec.trampoline_to_func_) {
            if (name == fn) { cpu.regs[0] = va; return true; }
        }
        // Own range [base+0x1000, base+0x10000): IAT trampolines sit below, synthetic ones above.
        static uint32_t gpa_count = 0;
        if (gpa_count >= (0x10000u - 0x1000u) / 4u) return false;
        const uint32_t tramp = kTrampolineBase + 0x1000u + (gpa_count++) * 4u;
        exec.trampoline_to_func_[tramp] = fn;
        cpu.regs[0] = tramp;
        return true;
    });

    // GetModuleFileName: the exe (NULL or its base), a guest module's own path, a shimmed system DLL
    // under System32; any other handle keeps the old answer (the exe path).
    auto module_path = [](X86HybridExecutor& exec, uint32_t mod) -> std::string {
        if (mod == 0 || mod == exec.ImageBase()) return exec.GuestModulePath();
        for (const auto& [n, m] : exec.guest_modules_) if (m.base == mod) return m.guest_path;
        if (const char* sys = KnownSystemModuleName(mod)) {
            std::string file = sys;
            if (file.find('.') == std::string::npos) file += ".dll";
            return "C:\\Windows\\system32\\" + file;
        }
        return exec.GuestModulePath();
    };
    RegisterImportHandler("GetModuleFileNameA", [module_path](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t mod = 0, buf = 0, sz = 0;
        if (!exec.Pop32(cpu, mod) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, sz)) return false;
        const std::string path = module_path(exec, mod);
        const uint32_t n = std::min<uint32_t>(sz > 0 ? sz - 1 : 0, static_cast<uint32_t>(path.size()));
        if (n > 0) exec.WriteGuestBytes(buf, path.data(), n);
        const uint8_t nul = 0;
        if (sz > 0) exec.WriteGuestBytes(buf + n, &nul, 1);
        cpu.regs[0] = n;
        return true;
    });
    RegisterImportHandler("GetModuleFileNameW", [module_path](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t mod = 0, buf = 0, sz = 0;
        if (!exec.Pop32(cpu, mod) || !exec.Pop32(cpu, buf) || !exec.Pop32(cpu, sz)) return false;
        const std::string path = module_path(exec, mod);
        std::vector<uint16_t> wpath;
        wpath.reserve(path.size());
        for (unsigned char ch : path) wpath.push_back(static_cast<uint16_t>(ch));
        const uint32_t n = std::min<uint32_t>(sz > 0 ? sz - 1 : 0, static_cast<uint32_t>(wpath.size()));
        if (n > 0) exec.WriteGuestBytes(buf, wpath.data(), n * 2);
        const uint16_t nul = 0;
        if (sz > 0) exec.WriteGuestBytes(buf + n * 2, &nul, 2);
        cpu.regs[0] = n;
        return true;
    });

    // Process start with static game DLLs (BindStaticGameDlls): RunFromEntry enters here first, with
    // the entry point as the return address, and the initializers run before the exe's own code.
    process_init_tramp_ = RegisterSyntheticTrampoline("__macky_process_dll_init", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        exec.RunPendingDllInits(cpu, [](bool ok, HybridCpuState&, X86HybridExecutor&) {
            if (!ok) std::fprintf(stderr, "[x86 dll] a static DLL failed to initialize (Windows: STATUS_DLL_INIT_FAILED)\n");
        });
        return true;
    });
    (void)kReturnSentinel;
}

} // namespace macky
