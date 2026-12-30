// Real PE32+ (x86-64) guest DLL loader for X64HybridExecutor.
//
// Maps a game's own PE32+ DLLs (e.g. PlayFabServices.Win32.dll, PlayFabCore.Win32.dll,
// libHttpClient.Win32.dll) into guest memory, applies base relocations when the preferred
// ImageBase is already taken, recursively loads dependent game DLLs, binds their IATs
// (forwarding host data-import patches and shims), runs TLS callbacks and
// DllMain(DLL_PROCESS_ATTACH), and patches matching main-image IAT slots.

#include "macky/prepare.hpp"
#include "macky/x64_recomp/x64_guest_dll_cache.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <unordered_set>
#include <utility>

namespace macky {

namespace {

std::string LowerStr(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string NormalizeDllName(const std::string& raw) {
    std::string s = raw;
    const size_t slash = s.find_last_of("\\/");
    if (slash != std::string::npos) s = s.substr(slash + 1);
    s = LowerStr(std::move(s));
    if (s.size() < 4 || s.substr(s.size() - 4) != ".dll") s += ".dll";
    return s;
}

// System / host-shimmed DLLs that must NEVER be loaded from disk as guest PE32+ binaries.
bool IsHostShimmedDll(const std::string& lower_dll) {
    if (lower_dll.rfind("api-ms-win-", 0) == 0 || lower_dll.rfind("ext-ms-win-", 0) == 0) return true;
    static const std::unordered_set<std::string> kHost = {
        "ntdll.dll",        "kernel32.dll",       "kernelbase.dll",     "user32.dll",
        "gdi32.dll",        "advapi32.dll",       "shell32.dll",        "shlwapi.dll",
        "ole32.dll",        "oleaut32.dll",       "combase.dll",        "rpcrt4.dll",
        "ucrtbase.dll",     "msvcrt.dll",         "msvcp140.dll",       "vcruntime140.dll",
        "vcruntime140_1.dll","concrt140.dll",     "ws2_32.dll",         "iphlpapi.dll",
        "winhttp.dll",      "wininet.dll",        "crypt32.dll",        "bcrypt.dll",
        "secur32.dll",      "winmm.dll",          "imm32.dll",          "version.dll",
        "psapi.dll",        "dbghelp.dll",        "imagehlp.dll",       "d3d12.dll",
        "d3d12core.dll",    "dxgi.dll",           "d3d11.dll",          "d3dcompiler_47.dll",
        "msxml6.dll",       "steam_api64.dll",    "steamclient64.dll",  "amd_ags_x64.dll",
        "bugsplat64.dll",   "bugsplatrc64.dll",   "gfsdk_aftermath_lib.x64.dll",
        "xinput1_4.dll",    "xinput1_3.dll",      "xinput9_1_0.dll",    "powrprof.dll",
        "setupapi.dll",     "cfgmgr32.dll",       "wevtapi.dll",
    };
    return kHost.count(lower_dll) != 0;
}

// Case-insensitive lookup for `lower_filename` inside `dir`.
std::string FindFileInDirCaseInsensitive(const std::string& dir, const std::string& lower_filename) {
    if (dir.empty()) return {};
    // The directory entry is preferred over `dir/lower_filename`: on a case-insensitive volume the latter
    // also exists but carries the wrong case into the module's file name (Ldr, GetModuleFileName).
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (LowerStr(entry.path().filename().string()) == lower_filename) return entry.path().string();
    }
    const std::filesystem::path direct = std::filesystem::path(dir) / lower_filename;
    if (std::filesystem::is_regular_file(direct, ec)) return direct.string();
    return {};
}

bool ApplyBaseRelocations(X64GuestMemory& mem, const Pe64Image& pe, uint64_t actual_base, std::string& err) {
    const int64_t delta = static_cast<int64_t>(actual_base - pe.ImageBase());
    if (delta == 0) return true;
    const Pe64DataDirectory dir = pe.DataDirectory(Pe64Dir::BaseReloc);
    if (dir.rva == 0 || dir.size == 0) return true;
    uint32_t pos = 0;
    while (pos + 8 <= dir.size) {
        uint32_t page_rva = 0, block_size = 0;
        if (!pe.ReadU32AtRva(dir.rva + pos, page_rva) || !pe.ReadU32AtRva(dir.rva + pos + 4, block_size)) break;
        if (block_size < 8 || pos + block_size > dir.size) break;
        const uint32_t count = (block_size - 8) / 2;
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t entry = 0;
            if (!pe.ReadU16AtRva(dir.rva + pos + 8 + i * 2, entry)) continue;
            const uint16_t type = entry >> 12;
            const uint16_t off = entry & 0x0FFFu;
            const uint64_t va = actual_base + page_rva + off;
            if (type == 0) continue; // IMAGE_REL_BASED_ABSOLUTE
            if (type == 10) {        // IMAGE_REL_BASED_DIR64
                uint64_t v = 0;
                if (!mem.Read(va, &v, 8)) { err = "DIR64 reloc outside image"; return false; }
                v = static_cast<uint64_t>(static_cast<int64_t>(v) + delta);
                if (!mem.Write(va, &v, 8)) { err = "DIR64 reloc write failed"; return false; }
            } else if (type == 3) {  // IMAGE_REL_BASED_HIGHLOW
                uint32_t v = 0;
                if (!mem.Read(va, &v, 4)) { err = "HIGHLOW reloc outside image"; return false; }
                v = static_cast<uint32_t>(static_cast<int64_t>(v) + delta);
                if (!mem.Write(va, &v, 4)) { err = "HIGHLOW reloc write failed"; return false; }
            } else {
                err = "unsupported PE32+ relocation type " + std::to_string(type);
                return false;
            }
        }
        pos += block_size;
    }
    return true;
}

} // namespace

void X64HybridExecutor::SetGuestDllDirectory(const std::string& host_dir) {
    guest_dll_dir_ = host_dir;
}

uint64_t X64HybridExecutor::FindGuestDllBase(const std::string& dll) const {
    const std::string norm = NormalizeDllName(dll);
    for (const GuestDll& g : guest_dlls_)
        if (g.name == norm) return g.base;
    return 0;
}

uint64_t X64HybridExecutor::FindGuestDllExport(const std::string& dll, const std::string& function) const {
    const std::string norm = NormalizeDllName(dll);
    for (const GuestDll& g : guest_dlls_) {
        if (g.name != norm) continue;
        if (!function.empty() && function[0] == '#') {
            const uint32_t ord = static_cast<uint32_t>(std::strtoul(function.c_str() + 1, nullptr, 10));
            auto it = g.exports_by_ordinal.find(ord);
            return it == g.exports_by_ordinal.end() ? 0 : it->second;
        }
        auto it = g.exports_by_name.find(function);
        return it == g.exports_by_name.end() ? 0 : it->second;
    }
    return 0;
}

uint64_t X64HybridExecutor::GuestDllExportAt(uint64_t base, const std::string& function) const {
    for (const GuestDll& g : guest_dlls_) {
        if (g.base != base) continue;
        auto it = g.exports_by_name.find(function);
        return it == g.exports_by_name.end() ? 0 : it->second;
    }
    return 0;
}

uint64_t X64HybridExecutor::LoadPrivateGuestDll(const std::string& host_path, std::string* error) {
    for (const GuestDll& g : guest_dlls_)
        if (g.name == NormalizeDllName(host_path) + " (private)") return g.base;
    loading_private_dll_ = true;
    const uint64_t base = LoadGuestDll(host_path, error, true);
    loading_private_dll_ = false;
    return base;
}

bool X64HybridExecutor::AddThreadTlsBlock(uint64_t teb, const GuestDllTls& tls) {
    const uint64_t block = HeapAlloc(std::max<size_t>(tls.bytes.size(), 1), true);
    return block && WriteMem(block, tls.bytes.data(), tls.bytes.size()) && WriteU64(teb + 0x1000 + 8ull * tls.index, block);
}

// What the Windows loader does for a DLL with an IMAGE_TLS_DIRECTORY (LdrpAllocateTls): a slot of its own, written to the
// DLL's _tls_index, and one block per thread. Without it the DLL would use slot 0, the game's own thread-local variables.
bool X64HybridExecutor::SetUpGuestDllTls(const Pe64Tls& tls, int64_t delta) {
    if (!tls.present || tls.end_raw_data_va < tls.start_raw_data_va || !tls.index_va) return true;
    if (guest_dll_tls_.size() + 1 >= kMaxStaticTls) return false;
    GuestDllTls t;
    t.index = static_cast<uint32_t>(guest_dll_tls_.size()) + 1;
    const size_t raw = static_cast<size_t>(tls.end_raw_data_va - tls.start_raw_data_va);
    t.bytes.resize(raw + tls.size_of_zero_fill, 0);
    const uint64_t d = static_cast<uint64_t>(delta);
    if (raw && !ReadMem(tls.start_raw_data_va + d, t.bytes.data(), raw)) return false; // relocated already
    if (!WriteU32(tls.index_va + d, t.index)) return false;
    for (const auto& th : threads_)
        if (th->state != X64Thread::State::Finished && th->teb && !AddThreadTlsBlock(th->teb, t)) return false;
    guest_dll_tls_.push_back(std::move(t));
    return true;
}

uint64_t X64HybridExecutor::LoadGuestDll(const std::string& host_path, std::string* error, bool run_init) {
    auto fail = [&](const std::string& msg) -> uint64_t {
        if (error) *error = msg;
        return 0;
    };
    const bool hidden = std::exchange(loading_private_dll_, false); // its dependencies are ordinary DLLs
    const std::string dll_name = NormalizeDllName(host_path) + (hidden ? " (private)" : "");
    if (const uint64_t existing = FindGuestDllBase(dll_name)) return existing;

    Pe64Image pe;
    if (!pe.LoadFromFile(host_path)) return fail("LoadGuestDll(" + dll_name + "): " + pe.Error());
    const uint64_t image_size = (static_cast<uint64_t>(pe.SizeOfImage()) + 0xFFFull) & ~0xFFFull;
    const uint64_t reserve_size = (image_size + 0xFFFFull) & ~0xFFFFull;
    if (image_size == 0) return fail("LoadGuestDll(" + dll_name + "): zero SizeOfImage");

    // Pick a free 64 KiB-aligned guest address range: preferred base first, otherwise bump above 0x180000000.
    // Windows reserves at 64 KiB granularity while reporting exact page-aligned SizeOfImage in PEB->Ldr and VirtualQuery.
    auto range_free = [&](uint64_t cand) -> bool {
        for (uint64_t off = 0; off < reserve_size; off += 0x1000) {
            if (mem_.IsMapped(cand + off, 1)) return false;
        }
        return true;
    };
    // A native module of this DLL decides the base: it was built for one (x64_guest_dll_cache.hpp).
    if (!guest_dll_module_dir_) {
        const char* env = std::getenv("MACKY_X64_DLL_MODULES");
        guest_dll_module_dir_ = env ? env : "";
    }
    std::shared_ptr<NativeModule> native;
    if (!guest_dll_module_dir_->empty()) {
        const std::string path = X64GuestDllModulePath(*guest_dll_module_dir_, host_path, prepare::Sha256FileHex(host_path));
        std::error_code ec;
        std::string why = "none in the cache";
        if (std::filesystem::is_regular_file(path, ec)) {
            native = OpenNativeModule(path, why);
            if (native && !range_free(NativeModuleBase(*native))) {
                native.reset();
                why = "its address range is taken";
            }
        }
        if (!native) std::fprintf(stderr, "[x64 guest_dll] %s runs interpreted, no native module: %s\n", dll_name.c_str(), why.c_str());
    }
    uint64_t base = native ? NativeModuleBase(*native)
                    : (pe.ImageBase() && (pe.ImageBase() & 0xFFFFull) == 0 && range_free(pe.ImageBase()))
                        ? pe.ImageBase()
                        : 0;
    if (base == 0) {
        uint64_t cand = (next_guest_dll_base_ + 0xFFFFull) & ~0xFFFFull;
        while (!range_free(cand)) cand += 0x10000ull;
        base = cand;
    }
    if (!native) next_guest_dll_base_ = std::max(next_guest_dll_base_, base + reserve_size);

    if (!mem_.Map(base, image_size, dll_name)) return fail("LoadGuestDll(" + dll_name + "): map failed");

    // Copy headers and sections.
    const std::vector<uint8_t>& raw = pe.RawBytes();
    const size_t hdr = std::min<size_t>(pe.SizeOfHeaders(), raw.size());
    mem_.Write(base, raw.data(), hdr);
    for (const Pe64Section& s : pe.Sections()) {
        if (s.raw_size == 0 || s.raw_offset >= raw.size()) continue;
        uint64_t n = std::min<uint64_t>({s.raw_size, raw.size() - s.raw_offset,
                                         s.virtual_size ? static_cast<uint64_t>(s.virtual_size) : static_cast<uint64_t>(s.raw_size)});
        if (static_cast<uint64_t>(s.virtual_address) + n > image_size) n = image_size - s.virtual_address;
        if (!mem_.Write(base + s.virtual_address, raw.data() + s.raw_offset, n))
            return fail("LoadGuestDll(" + dll_name + "): section " + s.name + " write failed");
    }

    // Apply PE32+ base relocations when relocated.
    std::string reloc_err;
    if (!ApplyBaseRelocations(mem_, pe, base, reloc_err))
        return fail("LoadGuestDll(" + dll_name + "): " + reloc_err);

    if (native) {
        std::string why;
        if (AttachNativeModule(std::move(native), base, image_size, pe.Sections(), why))
            std::fprintf(stderr, "[x64 guest_dll] %s runs its native module\n", dll_name.c_str());
        else
            std::fprintf(stderr, "[x64 guest_dll] %s runs interpreted: %s\n", dll_name.c_str(), why.c_str());
    }

    if (!SetUpGuestDllTls(pe.Tls(), static_cast<int64_t>(base - pe.ImageBase()))) return fail("LoadGuestDll(" + dll_name + "): static TLS");

    // Record the module BEFORE binding imports so circular dependencies won't infinite-loop.
    GuestDll mod;
    mod.name = dll_name;
    mod.host_path = host_path;
    mod.base = base;
    mod.size = image_size;
    mod.entry_point = pe.EntryPointRva() ? (base + pe.EntryPointRva()) : 0;
    mod.sections = pe.Sections();
    for (const Pe64Export& exp : pe.Exports()) {
        if (!exp.forwarder.empty()) continue;
        const uint64_t va = base + exp.rva;
        mod.exports_by_ordinal[exp.ordinal] = va;
        if (!exp.name.empty()) mod.exports_by_name[exp.name] = va;
    }
    const size_t mod_idx = guest_dlls_.size();
    guest_dlls_.push_back(std::move(mod));
    if (!hidden)
        RegisterGuestDllInLdr(std::filesystem::path(host_path).filename().string(), base, static_cast<uint32_t>(image_size),
                              guest_dlls_[mod_idx].entry_point);

    const std::string parent_dir = std::filesystem::path(host_path).parent_path().string();

    // Recursively load dependent non-system guest DLLs found in the same directory.
    std::unordered_set<std::string> dep_dlls;
    for (const Pe64Import& imp : pe.Imports()) dep_dlls.insert(NormalizeDllName(imp.dll_name));
    for (const std::string& dep : dep_dlls) {
        if (IsHostShimmedDll(dep) || FindGuestDllBase(dep) != 0) continue;
        const std::string dep_path = FindFileInDirCaseInsensitive(parent_dir, dep);
        if (!dep_path.empty()) {
            std::string dep_err;
            if (LoadGuestDll(dep_path, &dep_err, run_init) == 0) {
                std::fprintf(stderr, "[x64 guest_dll] dependency %s failed: %s\n", dep.c_str(), dep_err.c_str());
                return fail(dep_err);
            }
        }
    }

    // Bind every IAT slot of this guest DLL.
    const int64_t delta = static_cast<int64_t>(base - pe.ImageBase());
    for (const Pe64Import& imp : pe.Imports()) {
        const std::string fn = imp.by_ordinal ? ("#" + std::to_string(imp.ordinal)) : imp.function_name;
        const uint64_t slot_va = base + imp.iat_rva;
        uint64_t target = 0;
        if (auto dit = data_import_patches_.find(fn); dit != data_import_patches_.end()) {
            target = dit->second;
        } else if (uint64_t gva = FindGuestDllExport(imp.dll_name, fn)) {
            target = gva;
        } else {
            target = AddImportTrampoline(imp.dll_name, fn);
        }
        if (target == 0 || !WriteU64(slot_va, target))
            return fail("LoadGuestDll(" + dll_name + "): IAT write failed for " + imp.dll_name + "!" + fn);
    }

    // On Windows, the main image's static IAT in .rdata is finalized before EntryPoint and mapped PAGE_READONLY;
    // mutating it lazily during execution breaks read-only section immutability. Only bind main-image IAT slots
    // before execution starts; once running, keep the stable trampolines in place and let DispatchImport forward
    // directly via ResolveGuestDllExport.
    size_t main_patched = 0;
    if (StepsExecuted() == 0 && !run_init) {
        for (const auto& [slot, tramp] : pe_iat_slots_) {
            const uint64_t idx = (tramp - kTrampolineBase) / kTrampolineStride;
            if (idx >= trampolines_.size()) continue;
            if (NormalizeDllName(trampolines_[idx].dll) != dll_name) continue;
            const uint64_t gva = FindGuestDllExport(dll_name, trampolines_[idx].function);
            if (gva != 0 && WriteU64(slot, gva)) ++main_patched;
        }
    }

    std::fprintf(stderr, "[x64 guest_dll] loaded %s at 0x%llx (size 0x%llx, %zu exports, %zu main IAT slots patched%s)\n",
                 dll_name.c_str(), static_cast<unsigned long long>(base), static_cast<unsigned long long>(image_size),
                 guest_dlls_[mod_idx].exports_by_name.size(), main_patched, delta ? ", relocated" : "");

    if (run_init) {
        guest_dlls_[mod_idx].initialized = true;
        // Run TLS callbacks (relocated by delta).
        for (uint64_t cb : pe.Tls().callbacks) {
            const uint64_t rcb = static_cast<uint64_t>(static_cast<int64_t>(cb) + delta);
            CallGuest(rcb, {base, 1 /*DLL_PROCESS_ATTACH*/, 0});
            if (GuestCallFailed()) return 0;
        }
        // Run DllMain(hinstDLL, DLL_PROCESS_ATTACH = 1, lpvReserved = 0).
        if (guest_dlls_[mod_idx].entry_point != 0) {
            CallGuest(guest_dlls_[mod_idx].entry_point, {base, 1, 0});
            if (GuestCallFailed()) return 0;
        }
    }
    return base;
}

uint64_t X64HybridExecutor::LoadGuestDllFromDirectory(const std::string& dll, std::string* error) {
    const std::string norm = NormalizeDllName(dll);
    if (const uint64_t base = FindGuestDllBase(norm)) return base;
    if (guest_dll_dir_.empty() || IsHostShimmedDll(norm)) return 0;
    const std::string path = FindFileInDirCaseInsensitive(guest_dll_dir_, norm);
    if (path.empty()) return 0;
    std::string err;
    const uint64_t base = LoadGuestDll(path, &err, true);
    if (base == 0 && !GuestCallFailed())
        std::fprintf(stderr, "[x64 guest_dll] LoadLibrary %s failed: %s\n", norm.c_str(), err.c_str());
    if (error) *error = err;
    return base;
}

std::string X64HybridExecutor::GuestDllFileName(uint64_t base) const {
    for (const GuestDll& g : guest_dlls_)
        if (g.base == base) return std::filesystem::path(g.host_path).filename().string();
    return {};
}

uint64_t X64HybridExecutor::ResolveGuestDllExport(const std::string& dll, const std::string& function) {
    const std::string norm = NormalizeDllName(dll);
    if (const uint64_t va = FindGuestDllExport(norm, function)) return va;
    if (guest_dll_dir_.empty() || IsHostShimmedDll(norm)) return 0;
    if (FindGuestDllBase(norm) != 0) return 0; // already loaded, export doesn't exist
    const std::string path = FindFileInDirCaseInsensitive(guest_dll_dir_, norm);
    if (path.empty()) return 0;
    std::string err;
    if (LoadGuestDll(path, &err, true) == 0) {
        if (!GuestCallFailed())
            std::fprintf(stderr, "[x64 guest_dll] lazy load %s failed: %s\n", norm.c_str(), err.c_str());
        return 0;
    }
    return FindGuestDllExport(norm, function);
}

} // namespace macky
