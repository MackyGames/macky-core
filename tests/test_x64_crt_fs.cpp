// x64 shims: api-ms-win-crt-filesystem-l1-1-0 (_[w]splitpath[_s], _[w]makepath[_s], _[w]fullpath, _[w]stat64[i32], _fstat64[i32],
// _[w]access[_s], _[w]mkdir, _[w]rmdir, _[w]unlink, remove / _wremove, rename / _wrename, _[w]chdir, _[w]getcwd, _chdrive,
// _getdrive, _lock_file / _unlock_file) against a host directory mapped as C:\Game (read-only) and C:\Save (writable).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_crt_fs.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;
using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr const char* kDll = "api-ms-win-crt-filesystem-l1-1-0.dll";
constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kPath = kData + 0x000, kA = kData + 0x800, kB = kData + 0x1000, kC = kData + 0x1800, kD = kData + 0x2000,
                   kBuf = kData + 0x3000, kStat = kData + 0x4000;
constexpr uint64_t kErr = ~0ull; // (int)-1 or NULL

struct Guest {
    X64HybridExecutor ex;
    explicit Guest(const macky::X64CrtShimConfig& cfg) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(kDll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    // int result
    int32_t I(const char* fn, std::initializer_list<uint64_t> a) { return static_cast<int32_t>(Call(fn, a)); }
    int Errno() {
        const uint64_t p = ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_errno"), {});
        return static_cast<int>(R32(p));
    }
    void SetErrno(int v) { ex.WriteU32(ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_errno"), {}), static_cast<uint32_t>(v)); }
    void PutW(uint64_t va, const std::string& s) {
        std::vector<uint16_t> w;
        for (unsigned char c : s) w.push_back(c);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), w.size() * 2));
    }
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint16_t R16(uint64_t va) { uint16_t v = 0; ex.ReadMem(va, &v, 2); return v; }
    std::string WStr(uint64_t va) {
        std::string s;
        for (;; va += 2) { uint16_t c = 0; ex.ReadMem(va, &c, 2); if (!c) return s; s.push_back(static_cast<char>(c)); }
    }
    std::string AStr(uint64_t va) { return ex.ReadCString(va, 1024); }
    void Fill(uint64_t va, size_t n, uint8_t b) { std::vector<uint8_t> v(n, b); ex.WriteMem(va, v.data(), n); }
};

void Touch(const fs::path& p, const std::string& text = "x") { std::ofstream f(p); f << text; }

// ---- wide / ANSI helpers over the guest ----
struct SplitOut { std::string drive, dir, fname, ext; };

// _wsplitpath into fixed 4 slots; null_mask bit i = pass NULL for output i.
SplitOut WSplit(Guest& g, const std::string& path, unsigned null_mask = 0) {
    g.PutW(kPath, path);
    const uint64_t slot[4] = {kA, kB, kC, kD};
    for (uint64_t s : slot) g.Fill(s, 16, 0xEE);
    g.Call("_wsplitpath", {kPath, (null_mask & 1) ? 0 : kA, (null_mask & 2) ? 0 : kB, (null_mask & 4) ? 0 : kC, (null_mask & 8) ? 0 : kD});
    SplitOut o;
    o.drive = (null_mask & 1) ? "<untouched>" : g.WStr(kA);
    o.dir = (null_mask & 2) ? "<untouched>" : g.WStr(kB);
    o.fname = (null_mask & 4) ? "<untouched>" : g.WStr(kC);
    o.ext = (null_mask & 8) ? "<untouched>" : g.WStr(kD);
    return o;
}
SplitOut ASplit(Guest& g, const std::string& path) {
    g.PutA(kPath, path);
    g.Call("_splitpath", {kPath, kA, kB, kC, kD});
    return {g.AStr(kA), g.AStr(kB), g.AStr(kC), g.AStr(kD)};
}

} // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / ("macky_x64_crt_fs_" + std::to_string(::getpid()));
    const fs::path game = root / "game", save = root / "save";
    fs::create_directories(game / "sub");
    fs::create_directories(save);
    Touch(game / "data.bin", "0123456789");
    Touch(game / "run.exe", "MZ");
    Touch(game / "sub" / "inner.txt", "hello");
    Touch(save / "slot1.sav", "save");
    Touch(game / "locked.txt", "ro");
    fs::permissions(game / "locked.txt", fs::perms::owner_read, fs::perm_options::replace);

    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.path_map.emplace_back("C:\\Game", game.string());
    cfg.path_map.emplace_back("C:\\Save", save.string());
    cfg.writable_prefixes.push_back("C:\\Save");
    Guest g(cfg);

    // ============================== pure core (header templates) ==============================
    {
        using namespace macky::crt_fs;
        auto s = SplitPath(std::string("C:\\dir\\sub/file.tar.gz"));
        assert(s.drive == "C:" && s.dir == "\\dir\\sub/" && s.fname == "file.tar" && s.ext == ".gz");
        s = SplitPath(std::string("file"));
        assert(s.drive.empty() && s.dir.empty() && s.fname == "file" && s.ext.empty());
        s = SplitPath(std::string("dir.d\\file"));
        assert(s.dir == "dir.d\\" && s.fname == "file" && s.ext.empty()); // the '.' sits before the last separator
        s = SplitPath(std::string(".cfg"));
        assert(s.fname.empty() && s.ext == ".cfg");
        s = SplitPath(std::string("C:file.txt"));
        assert(s.drive == "C:" && s.dir.empty() && s.fname == "file" && s.ext == ".txt");
        assert(MakePath(std::string("Cxyz"), std::string("\\a"), std::string("f"), std::string("txt")) == "C:\\a\\f.txt");
        assert(FullPath("C:\\Game", "sub\\..\\data.bin") == "C:\\Game\\data.bin");
        assert(FullPath("C:\\Game", "sub\\") == "C:\\Game\\sub\\");
        assert(ErrnoForWin32(2) == 2 && ErrnoForWin32(3) == 2 && ErrnoForWin32(5) == 13 && ErrnoForWin32(183) == 17 &&
               ErrnoForWin32(145) == 41 && ErrnoForWin32(87) == 22);
    }

    // ============================== _wsplitpath / _splitpath ==============================
    {
        SplitOut o = WSplit(g, "C:\\dir\\sub\\file.ext");
        assert(o.drive == "C:" && o.dir == "\\dir\\sub\\" && o.fname == "file" && o.ext == ".ext");
        o = WSplit(g, "dir\\file");                         // no drive, no extension
        assert(o.drive.empty() && o.dir == "dir\\" && o.fname == "file" && o.ext.empty());
        o = WSplit(g, "file.ext");                          // no drive, no dir
        assert(o.drive.empty() && o.dir.empty() && o.fname == "file" && o.ext == ".ext");
        o = WSplit(g, "C:\\");                              // only drive and root
        assert(o.drive == "C:" && o.dir == "\\" && o.fname.empty() && o.ext.empty());
        o = WSplit(g, "");
        assert(o.drive.empty() && o.dir.empty() && o.fname.empty() && o.ext.empty());
        o = WSplit(g, "C:/a/b.c", 1 | 8);                   // NULL drive and ext: left untouched, others filled
        assert(o.drive == "<untouched>" && o.ext == "<untouched>" && o.dir == "/a/" && o.fname == "b");
        o = WSplit(g, "C:\\a\\b.c", 2 | 4);
        assert(o.drive == "C:" && o.dir == "<untouched>" && o.fname == "<untouched>" && o.ext == ".c");
        o = WSplit(g, "C:\\a\\b.c", 15);                    // all NULL: nothing to write, no crash
        assert(o.drive == "<untouched>" && o.ext == "<untouched>");
        // legacy version truncates to _MAX_* - 1 instead of failing
        o = WSplit(g, std::string(300, 'n') + ".e");
        assert(o.fname.size() == 255 && o.ext == ".e");
        const SplitOut a = ASplit(g, "D:\\x\\y.z");
        assert(a.drive == "D:" && a.dir == "\\x\\" && a.fname == "y" && a.ext == ".z");
    }

    // ============================== _wsplitpath_s / _splitpath_s ==============================
    {
        g.PutW(kPath, "C:\\dir\\file.ext");
        g.SetErrno(0);
        // exact sizes: drive 3, dir 6 ("\dir\" + NUL), fname 5, ext 5
        assert(g.I("_wsplitpath_s", {kPath, kA, 3, kB, 6, kC, 5, kD, 5}) == 0);
        assert(g.WStr(kA) == "C:" && g.WStr(kB) == "\\dir\\" && g.WStr(kC) == "file" && g.WStr(kD) == ".ext");
        // one char short for the extension: ERANGE, every output cleared
        assert(g.I("_wsplitpath_s", {kPath, kA, 3, kB, 6, kC, 5, kD, 4}) == 34 && g.Errno() == 34);
        assert(g.R16(kA) == 0 && g.R16(kB) == 0 && g.R16(kC) == 0 && g.R16(kD) == 0);
        assert(g.I("_wsplitpath_s", {kPath, kA, 2, kB, 256, kC, 256, kD, 256}) == 34);   // drive needs 3
        // NULL output with size 0 is allowed; NULL with a size, or a buffer with size 0, is EINVAL
        g.Fill(kA, 16, 0xEE);
        assert(g.I("_wsplitpath_s", {kPath, 0, 0, kB, 256, 0, 0, 0, 0}) == 0 && g.WStr(kB) == "\\dir\\");
        assert(g.I("_wsplitpath_s", {kPath, 0, 3, kB, 256, kC, 256, kD, 256}) == 22 && g.Errno() == 22);
        assert(g.I("_wsplitpath_s", {kPath, kA, 0, kB, 256, kC, 256, kD, 256}) == 22);
        assert(g.I("_wsplitpath_s", {0, kA, 3, kB, 256, kC, 256, kD, 256}) == 22);        // NULL path
        g.PutA(kPath, "/usr/lib/libc.so");
        assert(g.I("_splitpath_s", {kPath, kA, 3, kB, 256, kC, 256, kD, 256}) == 0);
        assert(g.AStr(kA) == "" && g.AStr(kB) == "/usr/lib/" && g.AStr(kC) == "libc" && g.AStr(kD) == ".so");
        assert(g.I("_splitpath_s", {kPath, kA, 3, kB, 5, kC, 256, kD, 256}) == 34 && g.AStr(kB) == "");
        assert(g.I("_splitpath_s", {0, kA, 3, kB, 256, kC, 256, kD, 256}) == 22);
    }

    // ============================== _wmakepath / _makepath / _s ==============================
    {
        g.PutW(kA, "Cdrive");  // only the first character counts
        g.PutW(kB, "\\dir");   // no trailing separator: one is added
        g.PutW(kC, "file");
        g.PutW(kD, "ext");     // no dot: one is added
        g.Fill(kBuf, 64, 0);
        g.Call("_wmakepath", {kBuf, kA, kB, kC, kD});
        assert(g.WStr(kBuf) == "C:\\dir\\file.ext");
        g.PutW(kB, "dir/");   // already ends with a separator
        g.PutW(kD, ".txt");   // dot present
        g.Call("_wmakepath", {kBuf, 0, kB, kC, kD});          // NULL drive
        assert(g.WStr(kBuf) == "dir/file.txt");
        g.Call("_wmakepath", {kBuf, kA, 0, kC, 0});           // NULL dir and ext
        assert(g.WStr(kBuf) == "C:file");
        g.PutW(kA, "");
        g.Call("_wmakepath", {kBuf, kA, kA, kC, kA});         // empty strings behave as NULL
        assert(g.WStr(kBuf) == "file");
        g.PutA(kA, "D"); g.PutA(kB, "x"); g.PutA(kC, "y"); g.PutA(kD, "z");
        g.Call("_makepath", {kBuf, kA, kB, kC, kD});
        assert(g.AStr(kBuf) == "D:x\\y.z");
        // _s: sizes
        g.PutW(kA, "C"); g.PutW(kB, "\\dir"); g.PutW(kC, "file"); g.PutW(kD, "ext");
        assert(g.I("_wmakepath_s", {kBuf, 16, kA, kB, kC, kD}) == 0 && g.WStr(kBuf) == "C:\\dir\\file.ext"); // 15 + NUL
        assert(g.I("_wmakepath_s", {kBuf, 15, kA, kB, kC, kD}) == 34 && g.R16(kBuf) == 0 && g.Errno() == 34);
        assert(g.I("_wmakepath_s", {0, 16, kA, kB, kC, kD}) == 22);
        assert(g.I("_wmakepath_s", {kBuf, 0, kA, kB, kC, kD}) == 22);
        g.PutA(kA, "C"); g.PutA(kB, "\\d"); g.PutA(kC, "f"); g.PutA(kD, "e");
        assert(g.I("_makepath_s", {kBuf, 9, kA, kB, kC, kD}) == 0 && g.AStr(kBuf) == "C:\\d\\f.e");
        assert(g.I("_makepath_s", {kBuf, 8, kA, kB, kC, kD}) == 34 && g.AStr(kBuf) == "");
        assert(g.I("_makepath_s", {0, 8, kA, kB, kC, kD}) == 22);
    }

    // ============================== _wfullpath / _fullpath ==============================
    {
        g.PutW(kPath, "sub\\..\\data.bin");
        g.Fill(kBuf, 600, 0);
        assert(g.Call("_wfullpath", {kBuf, kPath, 260}) == kBuf && g.WStr(kBuf) == "C:\\Game\\data.bin");
        g.PutW(kPath, "C:\\a\\.\\b\\..\\c.txt");
        assert(g.Call("_wfullpath", {kBuf, kPath, 260}) == kBuf && g.WStr(kBuf) == "C:\\a\\c.txt");
        g.PutW(kPath, "\\root.txt");                           // rooted: current drive
        assert(g.Call("_wfullpath", {kBuf, kPath, 260}) && g.WStr(kBuf) == "C:\\root.txt");
        g.PutW(kPath, "C:/fwd/slash.txt");                     // '/' accepted
        assert(g.Call("_wfullpath", {kBuf, kPath, 260}) && g.WStr(kBuf) == "C:\\fwd\\slash.txt");
        // buffer too small: NULL + ERANGE
        g.PutW(kPath, "sub\\..\\data.bin");
        assert(g.Call("_wfullpath", {kBuf, kPath, 10}) == 0 && g.Errno() == 34);
        // absPath NULL: allocated on the guest heap
        const uint64_t blk = g.Call("_wfullpath", {0, kPath, 0});
        assert(blk != 0 && g.WStr(blk) == "C:\\Game\\data.bin");
        g.Call("free", {blk});
        // relPath NULL or "": the current directory
        assert(g.Call("_wfullpath", {kBuf, 0, 260}) == kBuf && g.WStr(kBuf) == "C:\\Game");
        g.PutW(kPath, "");
        assert(g.Call("_wfullpath", {kBuf, kPath, 260}) == kBuf && g.WStr(kBuf) == "C:\\Game");
        const uint64_t blk2 = g.Call("_wfullpath", {0, 0, 0});
        assert(blk2 != 0 && g.WStr(blk2) == "C:\\Game");
        // ANSI
        g.PutA(kPath, "sub\\x.txt");
        g.Fill(kBuf, 600, 0);
        assert(g.Call("_fullpath", {kBuf, kPath, 260}) == kBuf && g.AStr(kBuf) == "C:\\Game\\sub\\x.txt");
        const uint64_t blk3 = g.Call("_fullpath", {0, kPath, 0});
        assert(blk3 != 0 && g.AStr(blk3) == "C:\\Game\\sub\\x.txt");
        assert(g.Call("_fullpath", {kBuf, kPath, 5}) == 0 && g.Errno() == 34);
    }

    // ============================== _getcwd / _wgetcwd / _chdir / _wchdir / drives ==============================
    {
        g.Fill(kBuf, 200, 0);
        assert(g.Call("_getcwd", {kBuf, 100}) == kBuf && g.AStr(kBuf) == "C:\\Game");
        assert(g.Call("_getcwd", {kBuf, 7}) == 0 && g.Errno() == 34);       // needs 8
        assert(g.Call("_getcwd", {kBuf, 8}) == kBuf);
        assert(g.Call("_getcwd", {kBuf, 0}) == 0 && g.Errno() == 22);       // maxlen 0 with a buffer
        const uint64_t dup = g.Call("_getcwd", {0, 0});                      // NULL: allocated
        assert(dup != 0 && g.AStr(dup) == "C:\\Game");
        assert(g.Call("_wgetcwd", {kBuf, 100}) == kBuf && g.WStr(kBuf) == "C:\\Game");
        assert(g.Call("_wgetcwd", {kBuf, 3}) == 0 && g.Errno() == 34);
        const uint64_t wdup = g.Call("_wgetcwd", {0, 0});
        assert(wdup != 0 && g.WStr(wdup) == "C:\\Game");
        assert(g.I("_getdrive", {}) == 3);
        assert(g.I("_chdrive", {3}) == 0);
        assert(g.I("_chdrive", {4}) == -1 && g.Errno() == 13);               // D: does not exist
        assert(g.I("_chdrive", {0}) == -1);                                  // out of range

        g.PutW(kPath, "sub");
        assert(g.I("_wchdir", {kPath}) == 0);
        assert(g.Call("_getcwd", {kBuf, 100}) == kBuf && g.AStr(kBuf) == "C:\\Game\\sub");
        g.PutW(kPath, "inner.txt");                                          // relative to the new directory
        assert(g.I("_wstat64", {kPath, kStat}) == 0);
        g.PutA(kPath, "..");
        assert(g.I("_chdir", {kPath}) == 0 && g.Call("_getcwd", {kBuf, 100}) && g.AStr(kBuf) == "C:\\Game");
        g.PutA(kPath, "missing");
        assert(g.I("_chdir", {kPath}) == -1 && g.Errno() == 2);
        g.PutA(kPath, "data.bin");                                           // a file
        assert(g.I("_chdir", {kPath}) == -1 && g.Errno() == 20);
        assert(g.I("_chdir", {0}) == -1 && g.Errno() == 22);
        g.PutW(kPath, "");
        assert(g.I("_wchdir", {kPath}) == -1 && g.Errno() == 2);
        assert(g.Call("_getcwd", {kBuf, 100}) && g.AStr(kBuf) == "C:\\Game"); // failed calls leave it alone
    }

    // ============================== stat family ==============================
    {
        g.PutW(kPath, "C:\\Game\\data.bin");
        g.Fill(kStat, 64, 0xEE);
        assert(g.I("_wstat64", {kPath, kStat}) == 0);
        uint16_t mode = static_cast<uint16_t>(g.R32(kStat + 4) >> 16);       // st_mode at +6
        assert((mode & 0xF000) == 0x8000 && (mode & 0x1B6) == 0x1B6 && !(mode & 0x40)); // regular, r/w for u/g/o, no exec
        assert(g.R16(kStat + 8) == 1);                                       // st_nlink
        assert(g.R32(kStat) == 2);                                           // st_dev = C:
        assert(g.R64(kStat + 24) == 10);                                     // st_size (i64)
        assert(g.R64(kStat + 40) > 1000000000ull);                           // st_mtime in Unix seconds
        // 32-bit size layout
        g.Fill(kStat, 64, 0xEE);
        assert(g.I("_wstat64i32", {kPath, kStat}) == 0);
        assert(g.R32(kStat + 20) == 10 && g.R64(kStat + 32) > 1000000000ull);
        // ANSI versions, directory, executable bit, read-only bit
        g.PutA(kPath, "sub");
        assert(g.I("_stat64", {kPath, kStat}) == 0);
        mode = static_cast<uint16_t>(g.R32(kStat + 4) >> 16);
        assert((mode & 0xF000) == 0x4000 && (mode & 0x40) && g.R64(kStat + 24) == 0);
        g.PutA(kPath, "C:\\Game\\sub\\");                                    // trailing separator is fine on a directory
        assert(g.I("_stat64i32", {kPath, kStat}) == 0);
        g.PutA(kPath, "run.exe");
        assert(g.I("_stat64", {kPath, kStat}) == 0 && (g.R32(kStat + 4) >> 16 & 0x40));
        g.PutA(kPath, "locked.txt");
        assert(g.I("_stat64", {kPath, kStat}) == 0 && !(g.R32(kStat + 4) >> 16 & 0x80));   // read-only: no write bit
        // errors
        g.PutA(kPath, "nope.bin");
        assert(g.I("_stat64", {kPath, kStat}) == -1 && g.Errno() == 2);
        g.PutA(kPath, "nodir\\x.bin");
        assert(g.I("_stat64", {kPath, kStat}) == -1 && g.Errno() == 2);
        g.PutA(kPath, "data.bin\\");                                         // a file with a trailing separator
        assert(g.I("_stat64", {kPath, kStat}) == -1 && g.Errno() == 2);
        g.PutA(kPath, "*.bin");
        assert(g.I("_stat64", {kPath, kStat}) == -1 && g.Errno() == 2);
        g.PutA(kPath, "");
        assert(g.I("_stat64", {kPath, kStat}) == -1 && g.Errno() == 2);
        assert(g.I("_stat64", {0, kStat}) == -1 && g.Errno() == 22);
        g.PutA(kPath, "data.bin");
        assert(g.I("_stat64", {kPath, 0}) == -1 && g.Errno() == 22);
        // _fstat64: only stdin / stdout / stderr exist
        g.Fill(kStat, 64, 0);
        assert(g.I("_fstat64", {1, kStat}) == 0 && ((g.R32(kStat + 4) >> 16) & 0xF000) == 0x2000);
        assert(g.I("_fstat64i32", {2, kStat}) == 0 && ((g.R32(kStat + 4) >> 16) & 0xF000) == 0x2000);
        assert(g.I("_fstat64", {7, kStat}) == -1 && g.Errno() == 9);
        assert(g.I("_fstat64i32", {0xFFFFFFFFull, kStat}) == -1 && g.Errno() == 9);
        assert(g.I("_fstat64", {1, 0}) == -1 && g.Errno() == 22);
    }

    // ============================== _access family ==============================
    {
        g.PutW(kPath, "C:\\Game\\data.bin");
        assert(g.I("_waccess", {kPath, 0}) == 0 && g.I("_waccess", {kPath, 4}) == 0);
        assert(g.I("_waccess", {kPath, 2}) == -1 && g.Errno() == 13);        // the install directory is never writable
        assert(g.I("_waccess", {kPath, 6}) == -1 && g.Errno() == 13);
        assert(g.I("_waccess", {kPath, 1}) == -1 && g.Errno() == 22);        // bad mode
        g.PutW(kPath, "C:\\Save\\slot1.sav");
        assert(g.I("_waccess", {kPath, 6}) == 0);                            // writable prefix
        g.PutW(kPath, "C:\\Game\\missing");
        assert(g.I("_waccess", {kPath, 0}) == -1 && g.Errno() == 2);
        g.PutA(kPath, "sub");
        assert(g.I("_access", {kPath, 0}) == 0 && g.I("_access", {kPath, 4}) == 0);
        g.PutA(kPath, "locked.txt");
        assert(g.I("_access", {kPath, 2}) == -1 && g.Errno() == 13);
        // _waccess_s returns the errno value (and sets errno)
        g.PutW(kPath, "C:\\Game\\data.bin");
        g.SetErrno(0);
        assert(g.I("_waccess_s", {kPath, 4}) == 0);
        assert(g.I("_waccess_s", {kPath, 2}) == 13 && g.Errno() == 13);
        g.PutW(kPath, "C:\\Game\\missing");
        assert(g.I("_waccess_s", {kPath, 0}) == 2);
        assert(g.I("_waccess_s", {0, 0}) == 22);
        assert(g.I("_waccess_s", {kPath, 8}) == 22);
        g.PutA(kPath, "data.bin");
        assert(g.I("_access_s", {kPath, 0}) == 0);
        assert(g.I("_access", {0, 0}) == -1 && g.Errno() == 22);
    }

    // ============================== mkdir / rmdir / unlink / remove / rename ==============================
    {
        // The install directory is read-only: nothing is created, removed or moved there.
        g.PutW(kPath, "C:\\Game\\newdir");
        assert(g.I("_wmkdir", {kPath}) == -1 && g.Errno() == 13 && !fs::exists(game / "newdir"));
        g.PutA(kPath, "C:\\Game\\data.bin");
        assert(g.I("_unlink", {kPath}) == -1 && g.Errno() == 13 && fs::exists(game / "data.bin"));
        g.PutA(kPath, "data.bin");
        assert(g.I("remove", {kPath}) == -1 && g.Errno() == 13 && fs::exists(game / "data.bin"));
        g.PutW(kPath, "C:\\Game\\sub");
        assert(g.I("_wrmdir", {kPath}) == -1 && fs::exists(game / "sub"));
        g.PutW(kA, "C:\\Game\\data.bin"); g.PutW(kB, "C:\\Game\\moved.bin");
        assert(g.I("_wrename", {kA, kB}) == -1 && g.Errno() == 13 && fs::exists(game / "data.bin") && !fs::exists(game / "moved.bin"));
        g.PutA(kA, "C:\\Game\\data.bin"); g.PutA(kB, "C:\\Game\\moved.bin");
        assert(g.I("rename", {kA, kB}) == -1 && fs::exists(game / "data.bin"));
        // errors that come before the permission check
        g.PutA(kPath, "C:\\Game\\missing.bin");
        assert(g.I("_unlink", {kPath}) == -1 && g.Errno() == 2);
        assert(g.I("_unlink", {0}) == -1 && g.Errno() == 22);

        // Inside the writable prefix everything works on the host.
        g.PutW(kPath, "C:\\Save\\made");
        assert(g.I("_wmkdir", {kPath}) == 0 && fs::is_directory(save / "made"));
        assert(g.I("_wmkdir", {kPath}) == -1 && g.Errno() == 17);            // exists
        g.PutA(kPath, "C:\\Save\\made\\deeper");
        assert(g.I("_mkdir", {kPath}) == 0 && fs::is_directory(save / "made" / "deeper"));
        g.PutA(kPath, "C:\\Save\\no\\parent");
        assert(g.I("_mkdir", {kPath}) == -1 && g.Errno() == 2);
        g.PutW(kPath, "C:\\Save\\made");
        assert(g.I("_wrmdir", {kPath}) == -1 && g.Errno() == 41);            // not empty
        g.PutA(kPath, "C:\\Save\\made\\deeper");
        assert(g.I("_rmdir", {kPath}) == 0 && !fs::exists(save / "made" / "deeper"));
        g.PutW(kPath, "C:\\Save\\made");
        assert(g.I("_wrmdir", {kPath}) == 0 && !fs::exists(save / "made"));

        g.PutW(kA, "C:\\Save\\slot1.sav"); g.PutW(kB, "C:\\Save\\slot2.sav");
        assert(g.I("_wrename", {kA, kB}) == 0 && !fs::exists(save / "slot1.sav") && fs::exists(save / "slot2.sav"));
        Touch(save / "other.sav");
        g.PutA(kA, "C:\\Save\\other.sav"); g.PutA(kB, "C:\\Save\\slot2.sav");
        assert(g.I("rename", {kA, kB}) == -1 && g.Errno() == 17);            // rename never replaces
        g.PutA(kA, "C:\\Save\\absent.sav");
        assert(g.I("rename", {kA, kB}) == -1 && g.Errno() == 2);
        assert(g.I("rename", {0, kB}) == -1 && g.Errno() == 22);

        g.PutW(kPath, "C:\\Save\\slot2.sav");
        assert(g.I("_wunlink", {kPath}) == 0 && !fs::exists(save / "slot2.sav"));
        assert(g.I("_wunlink", {kPath}) == -1 && g.Errno() == 2);
        g.PutW(kPath, "C:\\Save\\other.sav");
        assert(g.I("_wremove", {kPath}) == 0 && !fs::exists(save / "other.sav"));
        Touch(save / "viaremove.sav");
        g.PutA(kPath, "C:\\Save\\viaremove.sav");
        assert(g.I("remove", {kPath}) == 0 && !fs::exists(save / "viaremove.sav"));
        Touch(save / "viaunlink.sav");
        g.PutA(kPath, "C:\\Save\\viaunlink.sav");
        assert(g.I("_unlink", {kPath}) == 0 && !fs::exists(save / "viaunlink.sav"));
        // a directory is not a file for remove / unlink
        fs::create_directories(save / "adir");
        g.PutA(kPath, "C:\\Save\\adir");
        assert(g.I("remove", {kPath}) == -1 && fs::exists(save / "adir"));
        g.PutA(kPath, "C:\\Save\\adir");
        assert(g.I("_rmdir", {kPath}) == 0);
    }

    // ============================== FILE* locks ==============================
    g.Call("_lock_file", {0x1234});
    g.Call("_unlock_file", {0x1234});

    fs::permissions(game / "locked.txt", fs::perms::owner_all, fs::perm_options::replace);
    fs::remove_all(root);
    std::puts("[x64_crt_fs] splitpath/makepath/fullpath (A, W, _s), stat/access/mkdir/rmdir/unlink/remove/rename/chdir/getcwd, read-only install dir OK");
    return 0;
}
