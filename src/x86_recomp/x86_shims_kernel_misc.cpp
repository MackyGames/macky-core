// Smaller KERNEL32/OLEAUT32 imports: environment variables, PE resources (read from the
// mapped image), console and pipe queries, disk information and change notifications.

#include "x86_shims_kernel_misc.hpp"

#include "macky/win32_vfs.hpp"

#include <cctype>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kErrorEnvVarNotFound = 203u;
constexpr uint32_t kErrorResourceTypeNotFound = 1813u;
constexpr uint32_t kErrorResourceNameNotFound = 1814u;

bool PopN(HybridCpuState& cpu, X86HybridExecutor& e, uint32_t* out, int n) {
    for (int i = 0; i < n; ++i) {
        if (!e.Pop32(cpu, out[i])) return false;
    }
    return true;
}

void Ret(HybridCpuState& cpu, uint32_t v) { cpu.regs[0] = v; }

// Resource directory of the mapped image (IMAGE_DIRECTORY_ENTRY_RESOURCE), or 0.
uint32_t ResourceRoot(X86HybridExecutor& e, uint32_t module) {
    const uint32_t base = module ? module : e.ImageBase();
    uint32_t lfanew = 0, rva = 0, size = 0;
    uint16_t mz = 0;
    if (!e.ReadGuestBytes(base, &mz, 2) || mz != 0x5A4Du) return 0;
    if (!e.ReadGuestU32(base + 0x3Cu, lfanew)) return 0;
    // PE32 optional header starts at lfanew + 24; data directories at +96; resources are #2.
    if (!e.ReadGuestU32(base + lfanew + 24u + 96u + 2u * 8u, rva) || !e.ReadGuestU32(base + lfanew + 24u + 96u + 2u * 8u + 4u, size)) return 0;
    return (rva && size) ? base + rva : 0;
}

// A resource id is an integer (<= 0xFFFF), "#123", or a name compared case-insensitively.
struct ResId {
    bool is_int = false;
    uint32_t id = 0;
    std::string name; // upper case
};

ResId ReadResId(X86HybridExecutor& e, uint32_t v, bool wide) {
    ResId r;
    if (v <= 0xFFFFu) { r.is_int = true; r.id = v; return r; }
    std::string s;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t ch = 0;
        if (wide) { uint16_t c = 0; if (!e.ReadGuestBytes(v + i * 2u, &c, 2)) break; ch = c; }
        else { uint8_t c = 0; if (!e.ReadGuestBytes(v + i, &c, 1)) break; ch = c; }
        if (!ch) break;
        s.push_back(static_cast<char>(std::toupper(static_cast<int>(ch & 0xFF))));
    }
    if (!s.empty() && s[0] == '#') { r.is_int = true; r.id = static_cast<uint32_t>(std::strtoul(s.c_str() + 1, nullptr, 10)); return r; }
    r.name = s;
    return r;
}

// Finds the entry matching `want` in the resource directory at `dir`; returns the entry's
// OffsetToData (high bit = subdirectory), or 0xFFFFFFFF. With want == nullptr, the first entry.
uint32_t FindEntry(X86HybridExecutor& e, uint32_t root, uint32_t dir, const ResId* want) {
    uint16_t named = 0, ids = 0;
    e.ReadGuestBytes(dir + 12u, &named, 2);
    e.ReadGuestBytes(dir + 14u, &ids, 2);
    for (uint32_t i = 0; i < static_cast<uint32_t>(named) + ids; ++i) {
        uint32_t name = 0, off = 0;
        e.ReadGuestU32(dir + 16u + i * 8u, name);
        e.ReadGuestU32(dir + 20u + i * 8u, off);
        if (!want) return off;
        if (name & 0x80000000u) {
            if (want->is_int) continue;
            const uint32_t str = root + (name & 0x7FFFFFFFu);
            uint16_t len = 0;
            e.ReadGuestBytes(str, &len, 2);
            if (len != want->name.size()) continue;
            bool same = true;
            for (uint16_t k = 0; k < len && same; ++k) {
                uint16_t c = 0;
                e.ReadGuestBytes(str + 2u + k * 2u, &c, 2);
                same = std::toupper(c & 0xFF) == static_cast<unsigned char>(want->name[k]);
            }
            if (same) return off;
        } else if (want->is_int && name == want->id) {
            return off;
        }
    }
    return 0xFFFFFFFFu;
}

} // namespace

void RegisterKernelMiscShims(X86HybridExecutor& exec) {
    auto env = std::make_shared<std::map<std::string, std::string>>();

    // FlushInstructionCache(hProcess, lpBaseAddress, dwSize): x86 keeps its instruction cache
    // coherent, so Windows only returns TRUE; the executor already notices guest writes to code
    // on its own. The SteamStub 3.1 loader (Sims 2 Legacy, 0xa11e2a73) resolves it for the DRM
    // module it maps and aborts with "Application load error" when it gets NULL.
    exec.RegisterImportHandler("FlushInstructionCache", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        for (auto& v : a) if (!e.Pop32(cpu, v)) return false;
        cpu.regs[0] = 1u;
        return true;
    });

    // GetEnvironmentVariableA(lpName, lpBuffer, nSize): the guest sees only what it set itself.
    exec.RegisterImportHandler("GetEnvironmentVariableA", [env](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = env->find(e.ReadGuestCString(a[0]));
        if (it == env->end()) { SetLastError(kErrorEnvVarNotFound); Ret(cpu, 0); return true; }
        const uint32_t len = static_cast<uint32_t>(it->second.size());
        if (a[1] && a[2] > len) { e.WriteGuestBytes(a[1], it->second.c_str(), len + 1u); Ret(cpu, len); }
        else Ret(cpu, len + 1u);
        return true;
    });
    exec.RegisterImportHandler("SetEnvironmentVariableA", [env](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        const std::string name = e.ReadGuestCString(a[0]);
        if (a[1]) (*env)[name] = e.ReadGuestCString(a[1], 32767); else env->erase(name);
        Ret(cpu, 1);
        return true;
    });
    exec.RegisterImportHandler("GetEnvironmentStrings", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        static uint32_t block = 0;
        if (!block) {
            block = e.GuestAlloc(16);
            e.WriteGuestBytes(block, "PATH=C:\\\0\0", 10);
        }
        Ret(cpu, block);
        return true;
    });
    exec.RegisterImportHandler("FreeEnvironmentStringsA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0;
        if (!e.Pop32(cpu, p)) return false;
        Ret(cpu, 1);
        return true;
    });

    // Resources of the main image: the HRSRC is the VA of the IMAGE_RESOURCE_DATA_ENTRY.
    for (bool wide : {false, true}) {
        exec.RegisterImportHandler(wide ? "FindResourceW" : "FindResourceA", [wide](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[3]{}; // hModule, lpName, lpType
            if (!PopN(cpu, e, a, 3)) return false;
            const uint32_t root = ResourceRoot(e, a[0]);
            const ResId type = ReadResId(e, a[2], wide), name = ReadResId(e, a[1], wide);
            uint32_t off = root ? FindEntry(e, root, root, &type) : 0xFFFFFFFFu;
            if (off == 0xFFFFFFFFu || !(off & 0x80000000u)) { SetLastError(kErrorResourceTypeNotFound); Ret(cpu, 0); return true; }
            off = FindEntry(e, root, root + (off & 0x7FFFFFFFu), &name);
            if (off == 0xFFFFFFFFu || !(off & 0x80000000u)) { SetLastError(kErrorResourceNameNotFound); Ret(cpu, 0); return true; }
            off = FindEntry(e, root, root + (off & 0x7FFFFFFFu), nullptr); // first language
            if (off == 0xFFFFFFFFu || (off & 0x80000000u)) { SetLastError(kErrorResourceNameNotFound); Ret(cpu, 0); return true; }
            Ret(cpu, root + off);
            return true;
        });
    }
    exec.RegisterImportHandler("LoadResource", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        uint32_t data_rva = 0;
        const uint32_t base = a[0] ? a[0] : e.ImageBase();
        Ret(cpu, (a[1] && e.ReadGuestU32(a[1], data_rva)) ? base + data_rva : 0u);
        return true;
    });
    exec.RegisterImportHandler("LockResource", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Ret(cpu, h);
        return true;
    });
    exec.RegisterImportHandler("SizeofResource", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        uint32_t size = 0;
        if (a[1]) e.ReadGuestU32(a[1] + 4u, size);
        Ret(cpu, size);
        return true;
    });

    // Memory queries.
    exec.RegisterImportHandler("IsBadCodePtr", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0;
        if (!e.Pop32(cpu, p)) return false;
        uint8_t b = 0;
        Ret(cpu, e.ReadGuestBytes(p, &b, 1) ? 0u : 1u);
        return true;
    });
    // VirtualQuery(lpAddress, PMEMORY_BASIC_INFORMATION, dwLength): one committed RW page region.
    exec.RegisterImportHandler("VirtualQuery", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        uint8_t probe = 0;
        const bool mapped = e.ReadGuestBytes(a[0], &probe, 1);
        if (!a[1] || a[2] < 28u) { Ret(cpu, 0); return true; }
        const uint32_t page = a[0] & ~0xFFFu;
        const uint32_t mbi[7] = {page, page, 0x04u /*PAGE_READWRITE*/, 0x1000u,
                                 mapped ? 0x1000u /*MEM_COMMIT*/ : 0x10000u /*MEM_FREE*/, mapped ? 0x04u : 0x01u,
                                 mapped ? 0x20000u /*MEM_PRIVATE*/ : 0u};
        e.WriteGuestBytes(a[1], mbi, sizeof(mbi));
        Ret(cpu, 28u);
        return true;
    });

    // Disks and directories.
    exec.RegisterImportHandler("GetLogicalDriveStringsA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        static const char kDrives[] = "C:\\\0"; // plus the final NUL: 5 bytes
        if (a[1] && a[0] >= 5u) { e.WriteGuestBytes(a[1], kDrives, 5u); Ret(cpu, 4u); }
        else Ret(cpu, 5u);
        return true;
    });
    // GetDiskFreeSpaceA(root, sectorsPerCluster, bytesPerSector, freeClusters, totalClusters)
    exec.RegisterImportHandler("GetDiskFreeSpaceA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        if (a[1]) e.WriteGuestU32(a[1], 8u);
        if (a[2]) e.WriteGuestU32(a[2], 512u);
        if (a[3]) e.WriteGuestU32(a[3], 0x00F00000u); // ~60 GB free, below 2^32 clusters
        if (a[4]) e.WriteGuestU32(a[4], 0x01E00000u);
        Ret(cpu, 1);
        return true;
    });
    exec.RegisterImportHandler("RemoveDirectoryA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t p = 0;
        if (!e.Pop32(cpu, p)) return false;
        Ret(cpu, 1); // like CreateDirectoryA: the guest never deletes real host folders
        return true;
    });
    exec.RegisterImportHandler("SetFileTime", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        Ret(cpu, 1);
        return true;
    });
    // Change notifications never fire (nothing else writes the game's folders).
    exec.RegisterImportHandler("FindFirstChangeNotificationA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        static uint32_t next = 0x00700000u;
        Ret(cpu, next += 4u);
        return true;
    });
    for (const char* one : {"FindNextChangeNotification", "FindCloseChangeNotification"}) {
        exec.RegisterImportHandler(one, [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t h = 0;
            if (!e.Pop32(cpu, h)) return false;
            Ret(cpu, 1);
            return true;
        });
    }

    // Console and pipes: there is no console.
    exec.RegisterImportHandler("SetConsoleCtrlHandler", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Ret(cpu, 1);
        return true;
    });
    for (const char* two_zero : {"GetConsoleMode", "SetConsoleMode", "SetStdHandle"}) {
        const bool ok = std::string(two_zero) == "SetStdHandle";
        exec.RegisterImportHandler(two_zero, [ok](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[2]{};
            if (!PopN(cpu, e, a, 2)) return false;
            Ret(cpu, ok ? 1u : 0u);
            return true;
        });
    }
    // GetConsoleCP / GetConsoleOutputCP: a GUI process with no console gets 0 (the CRT only asks
    // after GetConsoleMode succeeds, which it never does here).
    for (const char* cp : {"GetConsoleCP", "GetConsoleOutputCP"}) {
        exec.RegisterImportHandler(cp, [](HybridCpuState& cpu, X86HybridExecutor&) -> bool {
            Ret(cpu, 0);
            return true;
        });
    }
    // WriteConsole{A,W} / ReadConsole{A,W}(hConsole, buffer, count, lpCount, reserved): no console,
    // FALSE with 0 characters (ERROR_INVALID_HANDLE). The static CRT of the SteamStub DRM module
    // (steamdrmp.dll) imports both.
    for (const char* con : {"WriteConsoleA", "WriteConsoleW", "ReadConsoleA", "ReadConsoleW"}) {
        exec.RegisterImportHandler(con, [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[5]{};
            if (!PopN(cpu, e, a, 5)) return false;
            if (a[3]) e.WriteGuestU32(a[3], 0u);
            SetLastError(6u); // ERROR_INVALID_HANDLE
            Ret(cpu, 0);
            return true;
        });
    }
    exec.RegisterImportHandler("FlushConsoleInputBuffer", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        Ret(cpu, 0);
        return true;
    });
    exec.RegisterImportHandler("ReadConsoleInputA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        if (a[3]) e.WriteGuestU32(a[3], 0u);
        Ret(cpu, 0);
        return true;
    });
    exec.RegisterImportHandler("PeekNamedPipe", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        Ret(cpu, 0);
        return true;
    });

    // Interlocked SList (x86 SLIST_HEADER: +0 Next, +4 Depth (16 bits), +6 Sequence (16 bits)).
    // Guest threads never run in parallel inside an import, so plain reads/writes are atomic here.
    // InitializeSListHead lives in x86_shims_kernel.cpp; the DRM module of SteamStub imports
    // InterlockedFlushSList, the rest of the family comes with it.
    auto slist_get = [](X86HybridExecutor& e, uint32_t head, uint32_t& next, uint16_t& depth, uint16_t& seq) {
        uint32_t w1 = 0;
        if (!e.ReadGuestU32(head, next) || !e.ReadGuestU32(head + 4u, w1)) return false;
        depth = static_cast<uint16_t>(w1 & 0xFFFFu);
        seq = static_cast<uint16_t>(w1 >> 16);
        return true;
    };
    auto slist_set = [](X86HybridExecutor& e, uint32_t head, uint32_t next, uint16_t depth, uint16_t seq) {
        e.WriteGuestU32(head, next);
        e.WriteGuestU32(head + 4u, static_cast<uint32_t>(depth) | (static_cast<uint32_t>(seq) << 16));
    };
    exec.RegisterImportHandler("InterlockedFlushSList", [slist_get, slist_set](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t head = 0, next = 0;
        uint16_t depth = 0, seq = 0;
        if (!e.Pop32(cpu, head) || !slist_get(e, head, next, depth, seq)) return false;
        if (next) slist_set(e, head, 0u, 0u, seq);
        Ret(cpu, next);
        return true;
    });
    exec.RegisterImportHandler("InterlockedPushEntrySList", [slist_get, slist_set](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t head = 0, entry = 0, next = 0;
        uint16_t depth = 0, seq = 0;
        if (!e.Pop32(cpu, head) || !e.Pop32(cpu, entry) || !slist_get(e, head, next, depth, seq)) return false;
        e.WriteGuestU32(entry, next);
        slist_set(e, head, entry, static_cast<uint16_t>(depth + 1u), static_cast<uint16_t>(seq + 1u));
        Ret(cpu, next);
        return true;
    });
    exec.RegisterImportHandler("InterlockedPopEntrySList", [slist_get, slist_set](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t head = 0, next = 0;
        uint16_t depth = 0, seq = 0;
        if (!e.Pop32(cpu, head) || !slist_get(e, head, next, depth, seq)) return false;
        if (next) {
            uint32_t after = 0;
            if (!e.ReadGuestU32(next, after)) return false;
            slist_set(e, head, after, static_cast<uint16_t>(depth - 1u), static_cast<uint16_t>(seq + 1u));
        }
        Ret(cpu, next);
        return true;
    });
    exec.RegisterImportHandler("QueryDepthSList", [slist_get](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t head = 0, next = 0;
        uint16_t depth = 0, seq = 0;
        if (!e.Pop32(cpu, head) || !slist_get(e, head, next, depth, seq)) return false;
        Ret(cpu, depth);
        return true;
    });

    // ShellExecuteW: nothing is launched from the guest. SteamStub calls it to have Steam relaunch
    // the game (steam://run/<appid>); answering "success" without doing it would invent a launch,
    // so it reports SE_ERR_NOASSOC (31) and logs what was asked. (ShellExecuteA keeps its old stub.)
    exec.RegisterImportHandler("ShellExecuteW", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        auto read_w = [&e](uint32_t va) {
            std::string out;
            for (uint32_t i = 0; va && i < 2048; ++i) {
                uint16_t ch = 0;
                if (!e.ReadGuestBytes(va + 2u * i, &ch, 2) || ch == 0) break;
                out.push_back(ch < 0x80u ? static_cast<char>(ch) : '?');
            }
            return out;
        };
        std::fprintf(stderr, "[x86 ShellExecuteW] '%s' '%s' '%s' -> SE_ERR_NOASSOC (not launched)\n", read_w(a[1]).c_str(),
                     read_w(a[2]).c_str(), read_w(a[3]).c_str());
        Ret(cpu, 31u);
        return true;
    });

    // Locale helpers (ANSI): every character is a defined, printable one; mapping copies.
    exec.RegisterImportHandler("GetStringTypeA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{}; // Locale, dwInfoType, lpSrcStr, cchSrc, lpCharType
        if (!PopN(cpu, e, a, 5)) return false;
        uint32_t n = a[3];
        if (n == 0xFFFFFFFFu) n = static_cast<uint32_t>(e.ReadGuestCString(a[2], 4096).size()) + 1u;
        if (a[4] && n < 4096u) {
            std::vector<uint16_t> types(n, 0x0100u); // C1_DEFINED
            e.WriteGuestBytes(a[4], types.data(), types.size() * 2u);
        }
        Ret(cpu, 1);
        return true;
    });
    exec.RegisterImportHandler("LCMapStringA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{}; // Locale, dwMapFlags, lpSrcStr, cchSrc, lpDestStr, cchDest
        if (!PopN(cpu, e, a, 6)) return false;
        uint32_t n = a[3];
        if (n == 0xFFFFFFFFu) n = static_cast<uint32_t>(e.ReadGuestCString(a[2], 4096).size()) + 1u;
        if (n > 65536u) { Ret(cpu, 0); return true; }
        std::vector<uint8_t> buf(n, 0);
        e.ReadGuestBytes(a[2], buf.data(), n);
        for (uint8_t& c : buf) {
            if (a[1] & 0x100u) c = static_cast<uint8_t>(std::tolower(c));      // LCMAP_LOWERCASE
            else if (a[1] & 0x200u) c = static_cast<uint8_t>(std::toupper(c)); // LCMAP_UPPERCASE
        }
        if (a[5] == 0) { Ret(cpu, n); return true; }
        if (a[5] < n) { Ret(cpu, 0); return true; }
        e.WriteGuestBytes(a[4], buf.data(), n);
        Ret(cpu, n);
        return true;
    });
    exec.RegisterImportHandler("EnumSystemLocalesA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        Ret(cpu, 1);
        return true;
    });

    // WININET InternetOpenA(agent, access, proxy, bypass, flags): no internet session for x86 guests. NULL is the
    // answer callers handle first; The Sims 2 Legacy only opens one to post EA telemetry
    // (freeform-river.data.ea.com/genericEvents), so nothing is sent and the game goes on.
    exec.RegisterImportHandler("InternetOpenA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        SetLastError(12029u); // ERROR_INTERNET_CANNOT_CONNECT
        Ret(cpu, 0);
        return true;
    });

    // RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue): the MSVC __except/C++ EH
    // runtime unwinds its own frames afterwards; here the SEH chain (fs:[0]) is cut back to
    // TargetFrame. Intermediate handlers are not called with EXCEPTION_UNWINDING.
    exec.RegisterImportHandler("RtlUnwind", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        constexpr uint32_t kTeb = 0x7FFDE000u;
        if (a[0]) {
            uint32_t frame = 0;
            e.ReadGuestU32(kTeb, frame);
            for (int guard = 0; frame && frame != 0xFFFFFFFFu && frame != a[0] && guard < 4096; ++guard) {
                if (!e.ReadGuestU32(frame, frame)) break; // next record
            }
            e.WriteGuestU32(kTeb, a[0]);
        }
        Ret(cpu, a[3]);
        return true;
    });

    // SysReAllocString(BSTR* pbstr, const OLECHAR* psz): new BSTR from psz.
    exec.RegisterImportHandler("SysReAllocString", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        std::vector<uint16_t> s;
        for (uint32_t i = 0; a[1] && i < 65536u; ++i) {
            uint16_t c = 0;
            if (!e.ReadGuestBytes(a[1] + i * 2u, &c, 2) || !c) break;
            s.push_back(c);
        }
        const uint32_t bytes = static_cast<uint32_t>(s.size()) * 2u;
        const uint32_t blk = e.HeapAllocBlock(bytes + 6u, true);
        if (!blk) { Ret(cpu, 0); return true; }
        e.WriteGuestU32(blk, bytes);
        if (bytes) e.WriteGuestBytes(blk + 4u, s.data(), bytes);
        if (a[0]) e.WriteGuestU32(a[0], blk + 4u);
        Ret(cpu, 1);
        return true;
    });
}

} // namespace macky
