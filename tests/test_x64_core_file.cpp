// x64 shims: the api-ms-win-core-file family on top of GuestPathMap and writable_prefixes: GetFileAttributesEx,
// FindFirstFile[Ex] / FindNextFile / FindClose (wildcards), GetFileInformationByHandle[Ex], Get/SetFileTime, GetFileType,
// GetFinalPathNameByHandle, WriteFile / FlushFileBuffers / SetEndOfFile (writable zone vs read-only install folder),
// GetFullPathName, GetTempPath / GetTempFileName, GetDiskFreeSpace[Ex], SetFileAttributes, LockFile.

#include "macky/x64_recomp/x64_files.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kName = kData + 0x100, kName2 = kData + 0x400, kOut = kData + 0x800, kBuf = kData + 0x1000,
                   kFind = kData + 0x3000, kFind2 = kData + 0x3400, kOut2 = kData + 0x900;
constexpr uint64_t kInvalid = 0xFFFFFFFFFFFFFFFFull;
constexpr uint32_t kRead = 0x80000000u, kWrite = 0x40000000u, kAppend = 0x4u;

namespace fs = std::filesystem;

struct Guest {
    X64HybridExecutor ex;
    Guest(const std::string& install, const std::string& scratch) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        cfg.path_map.emplace_back("C:\\Game", install);
        cfg.path_map.emplace_back("C:\\Scratch", scratch);
        cfg.writable_prefixes.push_back("C:\\Scratch");
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint32_t Err() { return static_cast<uint32_t>(Call("GetLastError", {})); }
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    void PutW(uint64_t va, const std::string& s) {
        std::vector<uint16_t> w;
        for (unsigned char c : s) w.push_back(c);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), w.size() * 2));
    }
    uint32_t R32(uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; }
    uint64_t R64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    std::string Mem(uint64_t va, size_t n) { std::string s(n, 0); assert(ex.ReadMem(va, s.data(), n)); return s; }
    std::string WStr(uint64_t va) {
        std::string s;
        for (;; va += 2) {
            uint16_t c = 0;
            assert(ex.ReadMem(va, &c, 2));
            if (c == 0) return s;
            s.push_back(static_cast<char>(c));
        }
    }
    std::string AStr(uint64_t va) {
        std::string s;
        for (;; ++va) {
            char c = 0;
            assert(ex.ReadMem(va, &c, 1));
            if (c == 0) return s;
            s.push_back(c);
        }
    }
    uint64_t OpenW(const std::string& n, uint32_t access, uint32_t disp, uint32_t flags = 0x80) {
        PutW(kName, n);
        return Call("CreateFileW", {kName, access, 1, 0, disp, flags, 0});
    }
    // GetFileAttributesEx result of the W variant
    uint64_t AttrEx(const std::string& n) { PutW(kName, n); return Call("GetFileAttributesExW", {kName, 0, kOut}); }
    // names of a FindFirstFileW / FindNextFileW run over `pattern`, in listing order; "" + error code when the first call fails
    std::vector<std::string> Find(const std::string& pattern, uint32_t* err = nullptr) {
        std::vector<std::string> names;
        PutW(kName, pattern);
        const uint64_t h = Call("FindFirstFileW", {kName, kFind});
        if (h == kInvalid) { if (err) *err = Err(); return names; }
        names.push_back(WStr(kFind + 44));
        while (Call("FindNextFileW", {h, kFind}) == 1) names.push_back(WStr(kFind + 44));
        assert(Err() == 18); // ERROR_NO_MORE_FILES
        assert(Call("FindClose", {h}) == 1);
        return names;
    }
};

std::string Slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

} // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / "macky_x64_core_file_test";
    fs::remove_all(root);
    fs::create_directories(root / "install" / "sub");
    fs::create_directories(root / "scratch");
    { std::ofstream(root / "install" / "data.bin", std::ios::binary) << "0123456789"; }
    { std::ofstream(root / "install" / "sub" / "a.txt") << "a"; }
    { std::ofstream(root / "install" / "sub" / "b.log") << "bb"; }
    { std::ofstream(root / "install" / "sub" / "C.TXT") << "ccc"; }
    { std::ofstream(root / "install" / "sub" / "noext") << "n"; }
    const std::string install = (root / "install").string();
    Guest g(install, (root / "scratch").string());

    // ---- GetFileAttributesEx ----
    for (const bool wide : {true, false}) {
        auto put = [&](const std::string& n) { if (wide) g.PutW(kName, n); else g.PutA(kName, n); };
        const char* fn = wide ? "GetFileAttributesExW" : "GetFileAttributesExA";
        put("C:\\Game\\DATA.bin");
        assert(g.Call(fn, {kName, 0, kOut}) == 1);
        assert(g.R32(kOut) == 0x20 && g.R32(kOut + 28) == 0 && g.R32(kOut + 32) == 10);
        assert(g.R64(kOut + 20) != 0 && g.R64(kOut + 4) != 0); // creation and write time are filled (FILETIME > 1601)
        put("C:\\Game\\sub");
        assert(g.Call(fn, {kName, 0, kOut}) == 1 && g.R32(kOut) == 0x10 && g.R32(kOut + 32) == 0);
        put("sub\\a.txt"); // relative to the current directory (C:\Game)
        assert(g.Call(fn, {kName, 0, kOut}) == 1 && g.R32(kOut + 32) == 1);
        put("C:\\Game\\nope.bin");
        assert(g.Call(fn, {kName, 0, kOut}) == 0 && g.Err() == 2);   // ERROR_FILE_NOT_FOUND
        put("C:\\Game\\nodir\\x.bin");
        assert(g.Call(fn, {kName, 0, kOut}) == 0 && g.Err() == 3);   // ERROR_PATH_NOT_FOUND
        put("C:\\Game\\data.bin\\");
        assert(g.Call(fn, {kName, 0, kOut}) == 0 && g.Err() == 123); // ERROR_INVALID_NAME: "file\"
        put("");
        assert(g.Call(fn, {kName, 0, kOut}) == 0 && g.Err() == 3);
        put("C:\\Game\\data.bin");
        assert(g.Call(fn, {kName, 1, kOut}) == 0 && g.Err() == 87);   // GetFileExMaxInfoLevel / unknown level
        assert(g.Call(fn, {0, 0, kOut}) == 0 && g.Err() == 87);       // NULL name
        assert(g.Call(fn, {kName, 0, 0}) == 0 && g.Err() == 87);      // NULL data
        put("C:\\");
        assert(g.Call(fn, {kName, 0, kOut}) == 1 && g.R32(kOut) == 0x16); // an unmapped drive root: DIRECTORY | HIDDEN | SYSTEM
    }

    // ---- FindFirstFile / FindNextFile / FindClose ----
    {
        const std::vector<std::string> all = {".", "..", "a.txt", "b.log", "C.TXT", "noext"};
        assert(g.Find("C:\\Game\\sub\\*") == all);
        assert(g.Find("C:\\Game\\sub\\*.*") == all); // "*.*" also matches a name without a dot
        assert(g.Find("C:\\Game\\sub\\*.txt") == (std::vector<std::string>{"a.txt", "C.TXT"})); // case-insensitive, sorted
        assert(g.Find("C:\\Game\\sub\\?.log") == (std::vector<std::string>{"b.log"}));
        assert(g.Find("C:\\Game\\sub\\a*") == (std::vector<std::string>{"a.txt"}));
        assert(g.Find("sub\\*.log") == (std::vector<std::string>{"b.log"})); // relative to the current directory
        assert(g.Find("C:\\Game\\sub\\NOEXT") == (std::vector<std::string>{"noext"})); // exact name, any case
        assert(g.Find("C:\\Game\\*") == (std::vector<std::string>{".", "..", "data.bin", "sub"}));
        uint32_t err = 0;
        assert(g.Find("C:\\Game\\sub\\*.zzz", &err).empty() && err == 2);   // ERROR_FILE_NOT_FOUND
        assert(g.Find("C:\\Game\\sub\\nope.txt", &err).empty() && err == 2);
        assert(g.Find("C:\\Game\\nodir\\*", &err).empty() && err == 3);     // ERROR_PATH_NOT_FOUND
        assert(g.Find("C:\\Game\\data.bin\\*", &err).empty() && err == 3);  // a file is not a folder
        assert(g.Find("C:\\Game\\*\\x", &err).empty() && err == 123);       // wildcard in the folder part
        assert(g.Find("", &err).empty() && err == 3);
        // What macOS leaves on an exFAT disk is not the game's (AoM Retold: 21 "._*.bank" that FMOD rejects); a name alone hides nothing
        std::filesystem::create_directories(root / "install" / "sub" / "banks");
        const std::string apple_double("\x00\x05\x16\x07\x00\x02\x00\x00Mac OS X        ", 24);
        for (const char* n : {"music.bank", "._game.bank", "._", "._short.bank"}) std::ofstream(root / "install" / "sub" / "banks" / n) << "data of the game";
        std::ofstream(root / "install" / "sub" / "banks" / "._short.bank", std::ios::trunc) << apple_double.substr(0, 4);
        for (const char* n : {"._music.bank", "._sub"}) std::ofstream(root / "install" / "sub" / "banks" / n, std::ios::binary) << apple_double;
        std::ofstream(root / "install" / "sub" / "banks" / ".DS_Store") << "Bud1";
        assert(g.Find("C:\\Game\\sub\\banks\\*.bank") == (std::vector<std::string>{"._game.bank", "._short.bank", "music.bank"}));
        assert(g.Find("C:\\Game\\sub\\banks\\*") == (std::vector<std::string>{".", "..", "._", "._game.bank", "._short.bank", "music.bank"}));
        assert(g.Find("C:\\Game\\sub\\banks\\._music.bank", &err).empty() && err == 2);
        assert(std::filesystem::exists(root / "install" / "sub" / "banks" / "._music.bank")); // hidden, never touched
        std::filesystem::remove_all(root / "install" / "sub" / "banks");
        // WIN32_FIND_DATAW of the entries: attributes, size, times
        g.PutW(kName, "C:\\Game\\*");
        const uint64_t h = g.Call("FindFirstFileW", {kName, kFind});
        assert(h != kInvalid && g.WStr(kFind + 44) == "." && g.R32(kFind) == 0x10);
        assert(g.Call("FindNextFileW", {h, kFind}) == 1 && g.WStr(kFind + 44) == "..");
        assert(g.Call("FindNextFileW", {h, kFind}) == 1 && g.WStr(kFind + 44) == "data.bin");
        assert(g.R32(kFind) == 0x20 && g.R32(kFind + 28) == 0 && g.R32(kFind + 32) == 10 && g.R64(kFind + 20) != 0);
        assert(g.R32(kFind + 564) == 0); // no alternate (8.3) name
        assert(g.Call("CloseHandle", {h}) == 0 && g.Err() == 6); // a find handle closes with FindClose only
        assert(g.Call("FindClose", {h}) == 1);
        assert(g.Call("FindClose", {h}) == 0 && g.Err() == 6);   // already closed
        assert(g.Call("FindNextFileW", {h, kFind}) == 0 && g.Err() == 6);
        // FindFirstFileA (WIN32_FIND_DATAA: name at 44)
        g.PutA(kName, "C:\\Game\\sub\\b*");
        const uint64_t ha = g.Call("FindFirstFileA", {kName, kFind});
        assert(ha != kInvalid && g.AStr(kFind + 44) == "b.log" && g.R32(kFind + 32) == 2);
        assert(g.Call("FindNextFileA", {ha, kFind}) == 0 && g.Err() == 18);
        assert(g.Call("FindClose", {ha}) == 1);
        // FindFirstFileExW(name, infoLevel, data, searchOp, filter, flags)
        g.PutW(kName, "C:\\Game\\sub\\*.log");
        const uint64_t hx = g.Call("FindFirstFileExW", {kName, 0, kFind, 0, 0, 0});
        assert(hx != kInvalid && g.WStr(kFind + 44) == "b.log");
        assert(g.Call("FindClose", {hx}) == 1);
        const uint64_t hb = g.Call("FindFirstFileExW", {kName, 1, kFind, 1, 0, 0}); // basic info, limit to directories (advisory)
        assert(hb != kInvalid && g.Call("FindClose", {hb}) == 1);
        assert(g.Call("FindFirstFileExW", {kName, 2, kFind, 0, 0, 0}) == kInvalid && g.Err() == 87);
        assert(g.Call("FindFirstFileExW", {kName, 0, kFind, 2, 0, 0}) == kInvalid && g.Err() == 50);
        assert(g.Call("FindFirstFileExW", {kName, 0, kFind, 0, 1, 0}) == kInvalid && g.Err() == 87);
        g.PutA(kName, "C:\\Game\\sub\\c*");
        const uint64_t hxa = g.Call("FindFirstFileExA", {kName, 0, kFind, 0, 0, 0});
        assert(hxa != kInvalid && g.AStr(kFind + 44) == "C.TXT" && g.Call("FindClose", {hxa}) == 1);
        // the directory walk of a writable folder sees what was created in it (below)
    }

    // ---- WriteFile / FlushFileBuffers / SetEndOfFile / handle information in the writable zone ----
    {
        const fs::path host = root / "scratch" / "w.bin";
        uint64_t h = g.OpenW("C:\\Scratch\\w.bin", kRead | kWrite, 1 /* CREATE_NEW */);
        assert(h != kInvalid && g.Err() == 0 && fs::exists(host));
        assert(g.OpenW("C:\\Scratch\\w.bin", kRead | kWrite, 1) == kInvalid && g.Err() == 80); // CREATE_NEW on an existing file
        assert(g.Call("GetFileType", {h}) == 1);
        assert(g.Call("ReadFile", {h, kBuf, 4, kOut, 0}) == 1 && g.R32(kOut) == 0);               // empty
        assert(g.ex.WriteMem(kBuf, "hello world", 11));
        assert(g.Call("WriteFile", {h, kBuf, 5, kOut, 0}) == 1 && g.R32(kOut) == 5);
        assert(g.Call("WriteFile", {h, kBuf + 5, 6, kOut, 0}) == 1 && g.R32(kOut) == 6);          // position advanced
        assert(g.Call("WriteFile", {h, kBuf, 3, 0, 0}) == 0 && g.Err() == 87);                      // neither written nor OVERLAPPED
        assert(g.Call("FlushFileBuffers", {h}) == 1);
        assert(Slurp(host) == "hello world");
        assert(g.Call("SetFilePointer", {h, 0, 0, 0}) == 0);
        assert(g.Call("ReadFile", {h, kData + 0x2000, 11, kOut, 0}) == 1 && g.Mem(kData + 0x2000, 11) == "hello world");
        // OVERLAPPED offset on a synchronous handle
        assert(g.ex.WriteMem(kOut2, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 20)); // Internal(8) InternalHigh(8) Offset(4)
        { uint32_t off = 6; assert(g.ex.WriteMem(kOut2 + 0x10, &off, 4)); }
        assert(g.ex.WriteMem(kBuf + 0x100, "WORLD", 5));
        assert(g.Call("WriteFile", {h, kBuf + 0x100, 5, kOut, kOut2}) == 1 && Slurp(host) == "hello WORLD");
        // SetEndOfFile at the current position
        assert(g.Call("SetFilePointer", {h, 5, 0, 0}) == 5);
        assert(g.Call("SetEndOfFile", {h}) == 1 && Slurp(host) == "hello" && g.Call("GetFileSize", {h, 0}) == 5);
        // GetFileInformationByHandle: attributes, times, size, links
        assert(g.Call("GetFileInformationByHandle", {h, kData + 0x2000}) == 1);
        assert(g.R32(kData + 0x2000) == 0x20 && g.R32(kData + 0x2000 + 32) == 0 && g.R32(kData + 0x2000 + 36) == 5 &&
               g.R32(kData + 0x2000 + 40) == 1 && g.R64(kData + 0x2000 + 20) != 0);
        assert(g.Call("GetFileInformationByHandle", {h, 0}) == 0 && g.Err() == 87);
        // GetFileInformationByHandleEx: FileBasicInfo 0, FileStandardInfo 1, FileNameInfo 2, FileAttributeTagInfo 9
        assert(g.Call("GetFileInformationByHandleEx", {h, 0, kBuf, 40}) == 1 && g.R32(kBuf + 32) == 0x20 && g.R64(kBuf + 16) != 0);
        assert(g.Call("GetFileInformationByHandleEx", {h, 0, kBuf, 39}) == 0 && g.Err() == 24); // ERROR_BAD_LENGTH
        assert(g.Call("GetFileInformationByHandleEx", {h, 1, kBuf, 24}) == 1 && g.R64(kBuf + 8) == 5 && g.R32(kBuf + 16) == 1 &&
               g.Mem(kBuf + 21, 1)[0] == 0);
        assert(g.Call("GetFileInformationByHandleEx", {h, 2, kBuf, 256}) == 1 && g.R32(kBuf) == 2 * 14 && g.ex.WriteMem(kBuf + 4 + 28, "\0\0", 2) && g.WStr(kBuf + 4) == "\\Scratch\\w.bin"); // FileName is not NUL-terminated: terminate it here
        assert(g.Call("GetFileInformationByHandleEx", {h, 9, kBuf, 8}) == 1 && g.R32(kBuf) == 0x20 && g.R32(kBuf + 4) == 0);
        assert(g.Call("GetFileInformationByHandleEx", {h, 0x30, kBuf, 64}) == 0 && g.Err() == 87);
        // GetFinalPathNameByHandleW: DOS, NT and NONE volume names; a short buffer answers the size needed
        assert(g.Call("GetFinalPathNameByHandleW", {h, kBuf, 64, 0}) == 20 && g.WStr(kBuf) == "\\\\?\\C:\\Scratch\\w.bin");
        assert(g.Call("GetFinalPathNameByHandleW", {h, kBuf, 64, 4}) == 14 && g.WStr(kBuf) == "\\Scratch\\w.bin");
        assert(g.Call("GetFinalPathNameByHandleW", {h, kBuf, 64, 2}) == 37 && g.WStr(kBuf) == "\\Device\\HarddiskVolume3\\Scratch\\w.bin");
        assert(g.Call("GetFinalPathNameByHandleW", {h, kBuf, 4, 0}) == 21 && g.Err() == 8);
        assert(g.Call("GetFinalPathNameByHandleA", {h, kBuf, 64, 0}) == 20 && g.AStr(kBuf) == "\\\\?\\C:\\Scratch\\w.bin");
        // Get/SetFileTime: 2020-01-01T00:00:00Z
        const uint64_t ft = 132223104000000000ull;
        assert(g.ex.WriteU64(kOut, ft));
        assert(g.Call("SetFileTime", {h, 0, kOut, kOut}) == 1);
        assert(g.Call("GetFileTime", {h, kBuf, kBuf + 8, kBuf + 16}) == 1 && g.R64(kBuf + 8) == ft && g.R64(kBuf + 16) == ft && g.R64(kBuf) != 0);
        assert(g.Call("GetFileTime", {h, 0, 0, kBuf + 24}) == 1 && g.R64(kBuf + 24) == ft);
        // LockFile / UnlockFile succeed on a file handle and fail on anything else
        assert(g.Call("LockFile", {h, 0, 0, 5, 0}) == 1 && g.Call("UnlockFile", {h, 0, 0, 5, 0}) == 1);
        assert(g.ex.WriteMem(kOut2, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 20));
        assert(g.Call("LockFileEx", {h, 2, 0, 5, 0, kOut2}) == 1 && g.Call("UnlockFileEx", {h, 0, 5, 0, kOut2}) == 1);
        assert(g.Call("LockFileEx", {h, 2, 0, 5, 0, 0}) == 0 && g.Err() == 87);
        assert(g.Call("LockFile", {0x9999, 0, 0, 5, 0}) == 0 && g.Err() == 6);
        assert(g.Call("CloseHandle", {h}) == 1);
        assert(g.Call("WriteFile", {h, kBuf, 1, kOut, 0}) == 0 && g.Err() == 6); // closed handle
        // a read-only handle on the same writable file cannot write, flush or truncate
        h = g.OpenW("C:\\Scratch\\w.bin", kRead, 3);
        assert(h != kInvalid);
        assert(g.Call("WriteFile", {h, kBuf, 1, kOut, 0}) == 0 && g.Err() == 5);
        assert(g.Call("FlushFileBuffers", {h}) == 0 && g.Err() == 5);
        assert(g.Call("SetEndOfFile", {h}) == 0 && g.Err() == 5);
        assert(g.Call("SetFileTime", {h, 0, kOut, kOut}) == 0 && g.Err() == 5);
        assert(g.Call("CloseHandle", {h}) == 1 && Slurp(host) == "hello");
        // FILE_APPEND_DATA alone appends at the end whatever the position is
        h = g.OpenW("C:\\Scratch\\w.bin", kAppend | 0x100000 /* SYNCHRONIZE */, 3);
        assert(h != kInvalid);
        assert(g.Call("WriteFile", {h, kBuf + 0x100, 5, kOut, 0}) == 1 && Slurp(host) == "helloWORLD");
        assert(g.Call("CloseHandle", {h}) == 1);
        // CREATE_ALWAYS truncates (ERROR_ALREADY_EXISTS as the last error, still a handle); TRUNCATE_EXISTING needs GENERIC_WRITE
        h = g.OpenW("C:\\Scratch\\w.bin", kWrite, 2);
        assert(h != kInvalid && g.Err() == 183 && Slurp(host).empty());
        assert(g.Call("CloseHandle", {h}) == 1);
        assert(g.OpenW("C:\\Scratch\\w.bin", kRead, 5) == kInvalid && g.Err() == 87);
        // OPEN_ALWAYS creates a missing file (last error 0) and opens an existing one (183)
        h = g.OpenW("C:\\Scratch\\oa.txt", kWrite, 4);
        assert(h != kInvalid && g.Err() == 0 && fs::exists(root / "scratch" / "oa.txt") && g.Call("CloseHandle", {h}) == 1);
        h = g.OpenW("C:\\Scratch\\oa.txt", kWrite, 4);
        assert(h != kInvalid && g.Err() == 183 && g.Call("CloseHandle", {h}) == 1);
        assert(g.OpenW("C:\\Scratch\\nodir\\x.txt", kWrite, 1) == kInvalid && g.Err() == 3);
        // the writable zone lists what was created
        { const auto names = g.Find("C:\\Scratch\\*"); assert((names == std::vector<std::string>{".", "..", "oa.txt", "w.bin"})); }
        // NUL swallows writes; its type is FILE_TYPE_CHAR; it has no file information
        h = g.OpenW("NUL", kWrite, 3);
        assert(h != kInvalid && g.Call("WriteFile", {h, kBuf, 5, kOut, 0}) == 1 && g.R32(kOut) == 5);
        assert(g.Call("GetFileType", {h}) == 2 && g.Call("GetFileInformationByHandle", {h, kBuf}) == 0 && g.Err() == 1);
        assert(g.Call("CloseHandle", {h}) == 1);
        // SetFileInformationByHandle: EndOfFile 6, Allocation 5, Basic 0 (times), Disposition 4 (do not delete)
        h = g.OpenW("C:\\Scratch\\w.bin", kRead | kWrite | 0x10000 /* DELETE */, 3);
        assert(h != kInvalid);
        assert(g.ex.WriteMem(kBuf, "0123456789", 10) && g.Call("WriteFile", {h, kBuf, 10, kOut, 0}) == 1);
        assert(g.ex.WriteU64(kOut, 4) && g.Call("SetFileInformationByHandle", {h, 6, kOut, 8}) == 1 && Slurp(host) == "0123");
        assert(g.Call("SetFileInformationByHandle", {h, 6, kOut, 4}) == 0 && g.Err() == 24);
        assert(g.Call("SetFileInformationByHandle", {h, 5, kOut, 8}) == 1);
        assert(g.ex.WriteU64(kOut, 0) && g.Call("SetFileInformationByHandle", {h, 4, kOut, 1}) == 1);
        assert(g.Call("SetFileInformationByHandle", {h, 0x30, kOut, 8}) == 0 && g.Err() == 87);
        assert(g.Call("CloseHandle", {h}) == 1);
        // SetFileAttributesW READONLY: the file can no longer be opened for writing; cleared, it can
        g.PutW(kName, "C:\\Scratch\\w.bin");
        assert(g.Call("SetFileAttributesW", {kName, 1}) == 1);
        assert(g.OpenW("C:\\Scratch\\w.bin", kWrite, 3) == kInvalid && g.Err() == 5);
        assert(g.AttrEx("C:\\Scratch\\w.bin") == 1 && (g.R32(kOut) & 1));
        g.PutW(kName, "C:\\Scratch\\w.bin");
        assert(g.Call("SetFileAttributesW", {kName, 0x80}) == 1);
        h = g.OpenW("C:\\Scratch\\w.bin", kWrite, 3);
        assert(h != kInvalid && g.Call("CloseHandle", {h}) == 1);
        g.PutW(kName, "C:\\Scratch\\missing.bin");
        assert(g.Call("SetFileAttributesW", {kName, 1}) == 0 && g.Err() == 2);
    }

    // ---- the install folder is read-only: nothing is written, created or changed ----
    {
        const std::string before = Slurp(root / "install" / "data.bin");
        const uint64_t mtime_before = static_cast<uint64_t>(fs::last_write_time(root / "install" / "data.bin").time_since_epoch().count());
        uint64_t h = g.OpenW("C:\\Game\\data.bin", kRead, 3);
        assert(h != kInvalid);
        assert(g.ex.WriteMem(kBuf, "XXXX", 4));
        assert(g.Call("WriteFile", {h, kBuf, 4, kOut, 0}) == 0 && g.Err() == 5);
        assert(g.Call("FlushFileBuffers", {h}) == 0 && g.Err() == 5);
        assert(g.Call("SetEndOfFile", {h}) == 0 && g.Err() == 5);
        assert(g.ex.WriteU64(kOut, 132223104000000000ull) && g.Call("SetFileTime", {h, 0, kOut, kOut}) == 0 && g.Err() == 5);
        assert(g.ex.WriteU64(kOut, 0) && g.Call("SetFileInformationByHandle", {h, 6, kOut, 8}) == 0 && g.Err() == 5);
        assert(g.Call("SetFileInformationByHandle", {h, 0, kOut, 40}) == 0 && g.Err() == 5);
        assert(g.Call("GetFileType", {h}) == 1);
        assert(g.Call("CloseHandle", {h}) == 1);
        assert(g.OpenW("C:\\Game\\data.bin", kWrite, 3) == kInvalid && g.Err() == 5);
        assert(g.OpenW("C:\\Game\\data.bin", kRead | kWrite, 2) == kInvalid && g.Err() == 5);
        assert(g.OpenW("C:\\Game\\data.bin", kWrite, 5) == kInvalid && g.Err() == 5);
        assert(g.OpenW("C:\\Game\\new.bin", kWrite, 1) == kInvalid && g.Err() == 5); // creating in the install folder: denied
        assert(g.OpenW("C:\\Game\\sub\\new.bin", kWrite, 2) == kInvalid && g.Err() == 5);
        assert(g.OpenW("C:\\Game\\new.bin", kWrite, 4) == kInvalid && g.Err() == 5);
        g.PutW(kName, "C:\\Game\\data.bin");
        assert(g.Call("SetFileAttributesW", {kName, 1}) == 0 && g.Err() == 5);
        g.PutA(kName, "C:\\Game\\sub");
        g.PutA(kName2, "x");
        assert(g.Call("GetTempFileNameA", {kName, kName2, 0, kBuf}) == 0 && g.Err() == 5); // would create a file there
        assert(Slurp(root / "install" / "data.bin") == before);
        assert(static_cast<uint64_t>(fs::last_write_time(root / "install" / "data.bin").time_since_epoch().count()) == mtime_before);
        assert(!fs::exists(root / "install" / "new.bin") && !fs::exists(root / "install" / "sub" / "new.bin"));
        size_t entries = 0;
        for (const auto& e : fs::recursive_directory_iterator(root / "install")) { (void)e; ++entries; }
        assert(entries == 6); // data.bin, sub and the four files of sub (a.txt, b.log, C.TXT, noext): nothing else
    }

    // ---- GetFullPathName ----
    for (const bool wide : {true, false}) {
        auto put = [&](const std::string& n) { if (wide) g.PutW(kName, n); else g.PutA(kName, n); };
        auto str = [&](uint64_t va) { return wide ? g.WStr(va) : g.AStr(va); };
        const char* fn = wide ? "GetFullPathNameW" : "GetFullPathNameA";
        const uint64_t unit = wide ? 2 : 1;
        put("C:\\Game\\sub\\..\\data.bin");
        assert(g.Call(fn, {kName, 128, kBuf, kOut}) == 16 && str(kBuf) == "C:\\Game\\data.bin");
        assert(g.R64(kOut) == kBuf + 8 * unit); // file part: "data.bin"
        put("data.bin"); // relative to the current directory
        assert(g.Call(fn, {kName, 128, kBuf, 0}) == 16 && str(kBuf) == "C:\\Game\\data.bin");
        put("C:/Game/./sub/");
        assert(g.Call(fn, {kName, 128, kBuf, kOut}) == 12 && str(kBuf) == "C:\\Game\\sub\\" && g.R64(kOut) == 0); // trailing '\': no file part
        put("C:\\Game\\sub\\..\\data.bin");
        assert(g.Call(fn, {kName, 8, kBuf, kOut}) == 17); // too small: the size needed with the NUL
        assert(g.Call(fn, {kName, 0, 0, 0}) == 17);
        put("C:\\");
        assert(g.Call(fn, {kName, 128, kBuf, kOut}) == 3 && str(kBuf) == "C:\\" && g.R64(kOut) == 0);
        put("");
        assert(g.Call(fn, {kName, 128, kBuf, 0}) == 0 && g.Err() == 123);
        put("NUL");
        assert(g.Call(fn, {kName, 128, kBuf, kOut}) == 7 && str(kBuf) == "\\\\.\\NUL" && g.R64(kOut) == 0);
        assert(g.Call(fn, {0, 128, kBuf, 0}) == 0 && g.Err() == 87);
    }

    // ---- GetTempPath / GetTempFileName ----
    {
        const std::string tmp = "C:\\Users\\macky\\AppData\\Local\\Temp\\";
        assert(g.Call("GetTempPathW", {260, kBuf}) == tmp.size() && g.WStr(kBuf) == tmp);
        assert(g.Call("GetTempPathA", {260, kBuf}) == tmp.size() && g.AStr(kBuf) == tmp);
        assert(g.Call("GetTempPathW", {0, 0}) == tmp.size() + 1);
        assert(g.Call("GetTempPathW", {4, kBuf}) == tmp.size() + 1);
        g.PutA(kName, "C:\\Scratch");
        g.PutA(kName2, "macky");
        const uint64_t u = g.Call("GetTempFileNameA", {kName, kName2, 0, kBuf});
        assert(u != 0 && u <= 0xFFFF);
        const std::string made = g.AStr(kBuf);
        assert(made.rfind("C:\\Scratch\\mac", 0) == 0 && made.size() > 4 && made.substr(made.size() - 4) == ".tmp");
        { char hex[16]; std::snprintf(hex, sizeof hex, "%X", static_cast<unsigned>(u)); assert(made == "C:\\Scratch\\mac" + std::string(hex) + ".tmp"); }
        assert(fs::exists(root / "scratch" / made.substr(11))); // really created inside the writable folder
        const uint64_t u2 = g.Call("GetTempFileNameA", {kName, kName2, 0, kBuf});
        assert(u2 != 0 && u2 != u);
        assert(g.Call("GetTempFileNameA", {kName, kName2, 0x1234, kBuf}) == 0x1234 && g.AStr(kBuf) == "C:\\Scratch\\mac1234.tmp"); // named, not created
        assert(!fs::exists(root / "scratch" / "mac1234.tmp"));
        g.PutW(kName, "C:\\Scratch");
        g.PutW(kName2, "ab");
        assert(g.Call("GetTempFileNameW", {kName, kName2, 0x20, kBuf}) == 0x20 && g.WStr(kBuf) == "C:\\Scratch\\ab20.tmp");
        g.PutA(kName, "C:\\Scratch\\nodir");
        assert(g.Call("GetTempFileNameA", {kName, kName2, 0, kBuf}) == 0 && g.Err() == 3);
    }

    // ---- GetDiskFreeSpace / GetLogicalDrives ----
    {
        g.PutW(kName, "C:\\Game\\");
        assert(g.Call("GetDiskFreeSpaceExW", {kName, kOut, kOut + 8, kOut + 16}) == 1);
        const uint64_t avail = g.R64(kOut), total = g.R64(kOut + 8), freeb = g.R64(kOut + 16);
        assert(total > 0 && avail <= total && freeb <= total);
        assert(g.Call("GetDiskFreeSpaceExW", {kName, 0, kOut + 8, 0}) == 1 && g.R64(kOut + 8) == total);
        g.PutA(kName, "C:\\");
        assert(g.Call("GetDiskFreeSpaceExA", {kName, kOut, kOut + 8, kOut + 16}) == 1 && g.R64(kOut + 8) > 0); // unmapped drive root
        assert(g.Call("GetDiskFreeSpaceExW", {0, kOut, kOut + 8, kOut + 16}) == 1);                            // current drive
        g.PutW(kName, "C:\\Game\\nodir\\");
        assert(g.Call("GetDiskFreeSpaceExW", {kName, kOut, kOut + 8, kOut + 16}) == 0 && g.Err() == 3);
        assert(g.Call("GetDiskFreeSpaceW", {0, kOut, kOut + 4, kOut + 8, kOut + 12}) == 1 &&
               g.R32(kOut) == 8 && g.R32(kOut + 4) == 512 && g.R32(kOut + 12) > 0 && g.R32(kOut + 8) <= g.R32(kOut + 12));
        g.PutA(kName, "C:\\");
        assert(g.Call("GetDiskFreeSpaceA", {kName, kOut, kOut + 4, kOut + 8, kOut + 12}) == 1 && g.R32(kOut + 4) == 512);
        assert(g.Call("GetLogicalDrives", {}) == 4); // C: only, as GetLogicalDriveStrings says
    }

    // ---- the pure helpers ----
    assert(macky::GuestWildcardMatch("*", "x") && macky::GuestWildcardMatch("*.*", "noext") && macky::GuestWildcardMatch("*.*", "a.b.c"));
    assert(macky::GuestWildcardMatch("A?C", "abc") && !macky::GuestWildcardMatch("A?C", "ac") && !macky::GuestWildcardMatch("a*c", "ab"));
    assert(macky::GuestWildcardMatch("a*b*c", "aXbYbZc") && macky::GuestWildcardMatch("*a", "bba") && !macky::GuestWildcardMatch("*a", "bbab"));
    assert(macky::GuestWildcardMatch("*.txt", "A.TXT") && !macky::GuestWildcardMatch("*.txt", "txt") && macky::GuestWildcardMatch("x*.*", "xy"));

    fs::remove_all(root);
    std::puts("test_x64_core_file OK");
    return 0;
}
