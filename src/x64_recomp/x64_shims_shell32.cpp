// shell32.dll shims for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_shell32.hpp"

#include <algorithm>
#include <cstring>
#include <memory>

namespace macky {

namespace shell32 {

namespace {
bool IsBlank(char16_t c) { return c == u' ' || c == u'\t'; }
} // namespace

std::vector<std::u16string> CommandLineToArgv(const std::u16string& cmd, const std::u16string& exe_path) {
    std::vector<std::u16string> argv;
    if (cmd.empty()) { argv.push_back(exe_path); return argv; }
    size_t i = 0;
    const size_t n = cmd.size();
    // argv[0]: no escape processing.
    std::u16string a0;
    if (cmd[0] == u'"') {
        ++i;
        while (i < n && cmd[i] != u'"') a0.push_back(cmd[i++]);
        if (i < n) ++i; // closing quote
    } else {
        while (i < n && !IsBlank(cmd[i])) a0.push_back(cmd[i++]);
    }
    argv.push_back(a0);
    for (;;) {
        while (i < n && IsBlank(cmd[i])) ++i;
        if (i >= n) break;
        std::u16string arg;
        bool in_quote = false;
        while (i < n && (in_quote || !IsBlank(cmd[i]))) {
            if (cmd[i] == u'\\') {
                size_t bs = 0;
                while (i < n && cmd[i] == u'\\') { ++bs; ++i; }
                if (i < n && cmd[i] == u'"') {
                    arg.append(bs / 2, u'\\');
                    if (bs & 1) { arg.push_back(u'"'); ++i; }
                    // even count: the quote is left for the next iteration, where it toggles quoting
                } else {
                    arg.append(bs, u'\\');
                }
            } else if (cmd[i] == u'"') {
                if (in_quote && i + 1 < n && cmd[i + 1] == u'"') { arg.push_back(u'"'); i += 2; }
                else { in_quote = !in_quote; ++i; }
            } else {
                arg.push_back(cmd[i++]);
            }
        }
        argv.push_back(std::move(arg));
    }
    return argv;
}

namespace {

constexpr const char* kUser = "C:\\Users\\macky";

struct KnownFolder { Guid id; const char* sub; const char* root; }; // path = root + sub; root nullptr -> profile
#define G(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) {a, b, c, {d0, d1, d2, d3, d4, d5, d6, d7}}
const KnownFolder kKnown[] = {
    {G(0xFDD39AD0, 0x238F, 0x46AF, 0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7), "\\Documents", nullptr},        // Documents
    {G(0xF1B32785, 0x6FBA, 0x4FCF, 0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91), "\\AppData\\Local", nullptr},   // LocalAppData
    {G(0x3EB685DB, 0x65F9, 0x4CF6, 0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D), "\\AppData\\Roaming", nullptr}, // RoamingAppData
    {G(0xA520A1A4, 0x1780, 0x4FF6, 0xBD, 0x18, 0x16, 0x73, 0x43, 0xC5, 0xAF, 0x16), "\\AppData\\LocalLow", nullptr},// LocalAppDataLow
    {G(0x4C5C32FF, 0xBB9D, 0x43B0, 0xB5, 0xB4, 0x2D, 0x72, 0xE5, 0x4E, 0xAA, 0xA4), "\\Saved Games", nullptr},     // SavedGames
    {G(0x5E6C858F, 0x0E22, 0x4760, 0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73), "", nullptr},                   // Profile
    {G(0xB4BFCC3A, 0xDB2C, 0x424C, 0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41), "\\Desktop", nullptr},         // Desktop
    {G(0x374DE290, 0x123F, 0x4565, 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B), "\\Downloads", nullptr},        // Downloads
    {G(0x33E28130, 0x4E1E, 0x4676, 0x83, 0x5A, 0x98, 0x39, 0x5C, 0x3B, 0xC3, 0xBB), "\\Pictures", nullptr},        // Pictures
    {G(0x4BD8D571, 0x6D19, 0x48D3, 0xBE, 0x97, 0x42, 0x22, 0x20, 0x08, 0x0E, 0x43), "\\Music", nullptr},           // Music
    {G(0x18989B1D, 0x99B5, 0x455B, 0x84, 0x1C, 0xAB, 0x7C, 0x74, 0xE4, 0xDD, 0xFC), "\\Videos", nullptr},          // Videos
    {G(0x62AB5D82, 0xFDC1, 0x4DC3, 0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49, 0x5D, 0x97), "C:\\ProgramData", ""},        // ProgramData
    {G(0xDFDF76A2, 0xC82A, 0x4D63, 0x90, 0x6A, 0x56, 0x44, 0xAC, 0x45, 0x73, 0x85), "C:\\Users\\Public", ""},      // Public
    {G(0x905E63B6, 0xC1BF, 0x494E, 0xB2, 0x9C, 0x65, 0xB7, 0x32, 0xD3, 0xD2, 0x1A), "C:\\Program Files", ""},      // ProgramFiles
    {G(0x7C5A40EF, 0xA0FB, 0x4BFC, 0x87, 0x4A, 0xC0, 0xF2, 0xE0, 0xB9, 0xFA, 0x8E), "C:\\Program Files (x86)", ""},// ProgramFilesX86
    {G(0xF38BF404, 0x1D43, 0x42F2, 0x93, 0x05, 0x67, 0xDE, 0x0B, 0x28, 0xFC, 0x23), "C:\\Windows", ""},            // Windows
    {G(0x1AC14E77, 0x02E7, 0x4E5D, 0xB7, 0x44, 0x2E, 0xB1, 0xAE, 0x51, 0x98, 0xB7), "C:\\Windows\\System32", ""},  // System
    {G(0xFD228CB7, 0xAE11, 0x4AE3, 0x86, 0x4C, 0x16, 0xF3, 0x91, 0x0A, 0xB8, 0xFE), "C:\\Windows\\Fonts", ""},     // Fonts
};
#undef G

// FOLDERID_ByGUID -> path. Entries with a non-null root are absolute.
std::string Compose(const KnownFolder& k) { return k.root ? std::string(k.sub) : std::string(kUser) + k.sub; }

} // namespace

bool KnownFolderPath(const Guid& id, std::string& path) {
    for (const KnownFolder& k : kKnown) {
        if (k.id.d1 == id.d1 && k.id.d2 == id.d2 && k.id.d3 == id.d3 && std::memcmp(k.id.d4, id.d4, 8) == 0) {
            path = Compose(k);
            return true;
        }
    }
    return false;
}

bool CsidlPath(uint32_t csidl, std::string& path) {
    const std::string user = kUser;
    switch (csidl & 0xFFu) {
        case 0x00: case 0x10: path = user + "\\Desktop"; return true;             // DESKTOP, DESKTOPDIRECTORY
        case 0x05: path = user + "\\Documents"; return true;                       // PERSONAL
        case 0x0D: path = user + "\\Music"; return true;                           // MYMUSIC
        case 0x0E: path = user + "\\Videos"; return true;                          // MYVIDEO
        case 0x14: path = "C:\\Windows\\Fonts"; return true;                       // FONTS
        case 0x19: path = "C:\\Users\\Public\\Desktop"; return true;               // COMMON_DESKTOPDIRECTORY
        case 0x1A: path = user + "\\AppData\\Roaming"; return true;                // APPDATA
        case 0x1C: path = user + "\\AppData\\Local"; return true;                  // LOCAL_APPDATA
        case 0x23: path = "C:\\ProgramData"; return true;                          // COMMON_APPDATA
        case 0x24: path = "C:\\Windows"; return true;                              // WINDOWS
        case 0x25: path = "C:\\Windows\\System32"; return true;                    // SYSTEM
        case 0x26: path = "C:\\Program Files"; return true;                        // PROGRAM_FILES
        case 0x27: path = user + "\\Pictures"; return true;                        // MYPICTURES
        case 0x28: path = user; return true;                                       // PROFILE
        case 0x2A: path = "C:\\Program Files (x86)"; return true;                  // PROGRAM_FILESX86
        case 0x2B: path = "C:\\Program Files\\Common Files"; return true;          // PROGRAM_FILES_COMMON
        case 0x2C: path = "C:\\Program Files (x86)\\Common Files"; return true;    // PROGRAM_FILES_COMMONX86
        case 0x2E: path = "C:\\Users\\Public\\Documents"; return true;             // COMMON_DOCUMENTS
        default: return false;
    }
}

} // namespace shell32

namespace {

using R = X64CpuState;

constexpr uint32_t kErrorOutOfMemory = 14;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kSOk = 0;
constexpr uint32_t kEInvalidArg = 0x80070057, kEOutOfMemory = 0x8007000E, kFileNotFoundHr = 0x80070002;
constexpr uint64_t kSeErrAccessDenied = 5; // ShellExecute failure code (<= 32)
constexpr size_t kMaxCmdChars = 32768;

void SetLastError(X64HybridExecutor& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

std::u16string Widen(const std::string& s) {
    std::u16string w;
    for (unsigned char c : s) w.push_back(c);
    return w;
}

std::u16string ReadWide(X64HybridExecutor& e, uint64_t va, size_t max) {
    std::u16string s;
    for (size_t i = 0; i < max; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
        s.push_back(static_cast<char16_t>(c));
    }
    return s;
}

} // namespace

void RegisterX64Shell32Shims(X64HybridExecutor& ex, const std::string& module_path) {
    using H = X64HybridExecutor::ImportHandler;
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    const std::u16string exe = Widen(module_path);

    // LPWSTR* CommandLineToArgvW(LPCWSTR lpCmdLine, int* pNumArgs): one heap block, LPWSTR[argc + 1] (NULL-terminated)
    // followed by the strings; LocalFree(argv) releases everything.
    reg("CommandLineToArgvW", [exe](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t cmd_p = e.Arg(0), num_p = e.Arg(1);
        if (!num_p) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const std::u16string cmd = cmd_p ? ReadWide(e, cmd_p, kMaxCmdChars) : std::u16string();
        const std::vector<std::u16string> argv = shell32::CommandLineToArgv(cmd, exe);
        const size_t table = 8 * (argv.size() + 1);
        size_t total = table;
        for (const auto& a : argv) total += 2 * (a.size() + 1);
        const uint64_t blk = e.HeapAlloc(total, true);
        if (!blk) { SetLastError(e, kErrorOutOfMemory); Ret(cpu, 0); return true; }
        std::vector<uint8_t> image(total, 0);
        size_t off = table;
        for (size_t i = 0; i < argv.size(); ++i) {
            const uint64_t p = blk + off;
            std::memcpy(&image[8 * i], &p, 8);
            std::memcpy(&image[off], argv[i].data(), 2 * argv[i].size());
            off += 2 * (argv[i].size() + 1);
        }
        if (!e.WriteMem(blk, image.data(), image.size()) || !e.WriteU32(num_p, static_cast<uint32_t>(argv.size()))) {
            e.HeapFree(blk);
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        Ret(cpu, blk);
        return true;
    });

    // ole32 CoTaskMem*: the guest heap.
    reg("CoTaskMemAlloc", [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, e.HeapAlloc(std::max<uint64_t>(e.Arg(0), 1), false)); return true; });
    reg("CoTaskMemRealloc", [](X64CpuState& cpu, X64HybridExecutor& e) {
        if (e.Arg(1) == 0) { if (e.Arg(0)) e.HeapFree(e.Arg(0)); Ret(cpu, 0); return true; }
        Ret(cpu, e.HeapReAlloc(e.Arg(0), e.Arg(1), false));
        return true;
    });
    reg("CoTaskMemFree", [](X64CpuState&, X64HybridExecutor& e) { if (e.Arg(0)) e.HeapFree(e.Arg(0)); return true; });

    // HRESULT SHGetKnownFolderPath(REFKNOWNFOLDERID, DWORD flags, HANDLE token, PWSTR* ppszPath): CoTaskMem string.
    reg("SHGetKnownFolderPath", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t id_p = e.Arg(0), out_p = e.Arg(3);
        if (!out_p) { Ret(cpu, kEInvalidArg); return true; }
        e.WriteU64(out_p, 0);
        shell32::Guid id;
        uint8_t raw[16];
        std::string path;
        if (!id_p || !e.ReadMem(id_p, raw, 16)) { Ret(cpu, kEInvalidArg); return true; }
        std::memcpy(&id.d1, raw, 4); std::memcpy(&id.d2, raw + 4, 2); std::memcpy(&id.d3, raw + 6, 2); std::memcpy(id.d4, raw + 8, 8);
        if (!shell32::KnownFolderPath(id, path)) { Ret(cpu, kFileNotFoundHr); return true; }
        const std::u16string w = Widen(path);
        const uint64_t blk = e.HeapAlloc(2 * (w.size() + 1), true);
        if (!blk) { Ret(cpu, kEOutOfMemory); return true; }
        e.WriteMem(blk, w.data(), 2 * w.size());
        e.WriteU64(out_p, blk);
        Ret(cpu, kSOk);
        return true;
    });

    // Writes `path` into a MAX_PATH buffer, wide or ANSI. Returns false when it cannot be written.
    auto put_path = [](X64HybridExecutor& e, uint64_t buf, const std::string& path, bool wide) {
        if (wide) { const std::u16string w = Widen(path); return e.WriteMem(buf, w.data(), 2 * (w.size() + 1)); }
        return e.WriteMem(buf, path.c_str(), path.size() + 1);
    };
    // HRESULT SHGetFolderPath{A,W}(hwnd, csidl, hToken, dwFlags, pszPath): S_OK; E_INVALIDARG for an unknown CSIDL.
    auto folder_path = [put_path](bool wide) {
        return [=](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t buf = e.Arg(4);
            std::string path;
            if (!buf || !shell32::CsidlPath(static_cast<uint32_t>(e.Arg(1)), path)) { Ret(cpu, kEInvalidArg); return true; }
            Ret(cpu, put_path(e, buf, path, wide) ? kSOk : kEInvalidArg);
            return true;
        };
    };
    reg("SHGetFolderPathW", folder_path(true));
    reg("SHGetFolderPathA", folder_path(false));
    // BOOL SHGetSpecialFolderPath{A,W}(hwnd, pszPath, csidl, fCreate)
    auto special_path = [put_path](bool wide) {
        return [=](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t buf = e.Arg(1);
            std::string path;
            Ret(cpu, buf && shell32::CsidlPath(static_cast<uint32_t>(e.Arg(2)), path) && put_path(e, buf, path, wide) ? 1 : 0);
            return true;
        };
    };
    reg("SHGetSpecialFolderPathW", special_path(true));
    reg("SHGetSpecialFolderPathA", special_path(false));

    // HINSTANCE ShellExecute{A,W}: nothing is launched on the host from a guest call; the documented failure value
    // SE_ERR_ACCESSDENIED (5) is returned, as when a policy denies the verb.
    reg("ShellExecuteW", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, kSeErrAccessDenied); return true; });
    reg("ShellExecuteA", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, kSeErrAccessDenied); return true; });

    // HRESULT SHGetKnownFolderIDList(REFKNOWNFOLDERID rfid, DWORD dwFlags, HANDLE hToken, PIDLIST_ABSOLUTE* ppidl):
    // encodes a valid SHITEMID ({uint16_t cb, "MPID", utf8_path, '\0', uint16_t 0}) on the CoTaskMem/guest heap.
    reg("SHGetKnownFolderIDList", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t id_p = e.Arg(0), out_p = e.Arg(3);
        if (!out_p) { Ret(cpu, kEInvalidArg); return true; }
        e.WriteU64(out_p, 0);
        shell32::Guid id;
        uint8_t raw[16];
        std::string path;
        if (!id_p || !e.ReadMem(id_p, raw, 16)) { Ret(cpu, kEInvalidArg); return true; }
        std::memcpy(&id.d1, raw, 4); std::memcpy(&id.d2, raw + 4, 2); std::memcpy(&id.d3, raw + 6, 2); std::memcpy(id.d4, raw + 8, 8);
        if (!shell32::KnownFolderPath(id, path)) { Ret(cpu, kFileNotFoundHr); return true; }
        const uint16_t cb = static_cast<uint16_t>(2 + 4 + path.size() + 1);
        std::vector<uint8_t> pidl(cb + 2, 0);
        std::memcpy(pidl.data(), &cb, 2);
        std::memcpy(pidl.data() + 2, "MPID", 4);
        std::memcpy(pidl.data() + 6, path.c_str(), path.size() + 1);
        const uint64_t blk = e.HeapAlloc(pidl.size(), true);
        if (!blk) { Ret(cpu, kEOutOfMemory); return true; }
        e.WriteMem(blk, pidl.data(), pidl.size());
        e.WriteU64(out_p, blk);
        Ret(cpu, kSOk);
        return true;
    });
    // BOOL SHGetPathFromIDList{A,W}(PCIDLIST_ABSOLUTE pidl, LP{,W}STR pszPath)
    auto path_from_idlist = [put_path](bool wide) {
        return [put_path, wide](X64CpuState& cpu, X64HybridExecutor& e) {
            const uint64_t pidl = e.Arg(0), buf = e.Arg(1);
            if (!pidl || !buf) { Ret(cpu, 0); return true; }
            uint16_t cb = 0;
            char magic[4] = {};
            if (!e.ReadMem(pidl, &cb, 2) || cb < 7 || !e.ReadMem(pidl + 2, magic, 4) || std::memcmp(magic, "MPID", 4) != 0) {
                Ret(cpu, 0);
                return true;
            }
            const std::string path = e.ReadCString(pidl + 6, cb - 6);
            Ret(cpu, put_path(e, buf, path, wide) ? 1 : 0);
            return true;
        };
    };
    reg("SHGetPathFromIDListA", path_from_idlist(false));
    reg("SHGetPathFromIDListW", path_from_idlist(true));
    // void ILFree(PIDLIST_RELATIVE pidl) — also exported by ordinal #155 in shell32.dll.
    auto il_free = [](X64CpuState&, X64HybridExecutor& e) {
        if (e.Arg(0)) e.HeapFree(e.Arg(0));
        return true;
    };
    reg("ILFree", il_free);
    reg("shell32.dll!#155", il_free);
    // int SHFileOperationW(LPSHFILEOPSTRUCTW): honest cancelled (DE_OPCANCELLED = 0x75) without touching host files.
    reg("SHFileOperationW", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0x75); return true; });
    // HRESULT SHOpenFolderAndSelectItems(...): do not spawn Finder from guest.
    reg("SHOpenFolderAndSelectItems", [](X64CpuState& cpu, X64HybridExecutor&) { Ret(cpu, 0x80004001u); return true; });
}

} // namespace macky
