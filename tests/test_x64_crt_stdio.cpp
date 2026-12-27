// x64 shims: api-ms-win-crt-stdio-l1-1-0 (FILE* family, descriptors, scanf, vfprintf onto streams) against a host directory
// mapped as C:\Game (read-only) and C:\Save (writable): reads and writes in the writable folder, EACCES (and no change on
// the host) everywhere else, text / binary / ccs= modes, _s forms, pushback, positions, standard streams.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_crt_stdio.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;
using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr const char* kDll = "api-ms-win-crt-stdio-l1-1-0.dll";
constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kName = kData + 0x0000, kMode = kData + 0x0400, kBuf = kData + 0x1000, kOut = kData + 0x5000,
                   kVa = kData + 0x9000, kFmt = kData + 0xA000, kPtr = kData + 0xB000, kPtr2 = kData + 0xB100;
constexpr uint64_t kErr = ~0ull;

struct Guest {
    X64HybridExecutor ex;
    explicit Guest(const macky::X64CrtShimConfig& cfg) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x20000, "data"));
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
    int32_t I(const char* fn, std::initializer_list<uint64_t> a) { return static_cast<int32_t>(Call(fn, a)); }
    uint64_t ErrnoPtr() { return ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_errno"), {}); }
    int Errno() { return static_cast<int>(R32(ErrnoPtr())); }
    void SetErrno(int v) { ex.WriteU32(ErrnoPtr(), static_cast<uint32_t>(v)); }
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    void PutW(uint64_t va, const std::string& s) {
        std::vector<uint16_t> w;
        for (unsigned char c : s) w.push_back(c);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), w.size() * 2));
    }
    void PutBytes(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.data(), s.size())); }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    std::string AStr(uint64_t va) { return ex.ReadCString(va, 4096); }
    std::string WStr(uint64_t va) {
        std::string s;
        for (;; va += 2) { uint16_t c = 0; ex.ReadMem(va, &c, 2); if (!c) return s; s.push_back(static_cast<char>(c)); }
    }
    std::string Bytes(uint64_t va, size_t n) { std::string s(n, '\0'); ex.ReadMem(va, s.data(), n); return s; }

    // fopen / _wfopen with narrow text arguments.
    uint64_t Fopen(const std::string& name, const std::string& mode) { PutA(kName, name); PutA(kMode, mode); return Call("fopen", {kName, kMode}); }
    uint64_t Wfopen(const std::string& name, const std::string& mode) { PutW(kName, name); PutW(kMode, mode); return Call("_wfopen", {kName, kMode}); }
    // fwrite of `s` as `n` bytes
    size_t Fwrite(uint64_t f, const std::string& s) { PutBytes(kBuf, s); return static_cast<size_t>(Call("fwrite", {kBuf, 1, s.size(), f})); }
    std::string Fread(uint64_t f, size_t n) {
        const uint64_t got = Call("fread", {kBuf, 1, n, f});
        return Bytes(kBuf, static_cast<size_t>(got));
    }
};

std::string Slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
void Put(const fs::path& p, const std::string& text) { std::ofstream f(p, std::ios::binary); f << text; }

} // namespace

int main() {
    // ============================== pure core: mode strings and flags ==============================
    {
        using namespace macky::crt_stdio;
        OpenMode m;
        assert(ParseFopenMode("r", m) && m.read && !m.write && m.text && !m.Mutates());
        assert(ParseFopenMode("rb", m) && m.read && !m.text);
        assert(ParseFopenMode("rt", m) && m.read && m.text);
        assert(ParseFopenMode("w", m) && m.write && m.create && m.trunc && m.Mutates());
        assert(ParseFopenMode("wb", m) && !m.text && m.trunc);
        assert(ParseFopenMode("a", m) && m.append && m.create && !m.trunc);
        assert(ParseFopenMode("r+", m) && m.read && m.write && !m.create && m.Mutates());
        assert(ParseFopenMode("w+b", m) && m.read && m.write && m.trunc && !m.text);
        assert(ParseFopenMode("a+", m) && m.read && m.append);
        assert(ParseFopenMode("rbN", m) && !m.text && m.read);                // Windows-only suffix dropped
        assert(ParseFopenMode("rtSRD", m) && m.text);
        assert(ParseFopenMode("wx", m) && m.excl);
        assert(ParseFopenMode("r, ccs=UTF-8", m) == false);                    // a comma is not a flag
        assert(ParseFopenMode("r ccs=UTF-8", m) && m.enc == Enc::Utf8 && m.enc_explicit && m.text);
        assert(ParseFopenMode("w,ccs=UNICODE", m) == false);
        assert(ParseFopenMode("wccs=UTF-16LE", m) && m.enc == Enc::Utf16);
        assert(ParseFopenMode("rccs=unicode", m) && m.enc == Enc::Utf16);
        assert(!ParseFopenMode("", m) && !ParseFopenMode("x", m) && !ParseFopenMode("rbt", m) && !ParseFopenMode("r++", m));
        assert(!ParseFopenMode("rccs=UTF-9", m) && !ParseFopenMode("rx", m));
        assert(ParseOflag(0, m) && m.read && !m.write && m.text);
        assert(ParseOflag(kOWrOnly | kOCreat | kOTrunc | kOBinary, m) && !m.read && m.write && m.create && m.trunc && !m.text);
        assert(ParseOflag(kORdWr | kOAppend, m) && m.read && m.write && m.append);
        assert(ParseOflag(kOU8Text | kOWrOnly, m) && m.enc == Enc::Utf8);
        assert(ParseOflag(kOWText, m) && m.enc == Enc::Utf16);
        assert(!ParseOflag(3, m));
        assert(ParseOflag(kOTrunc, m) && !m.trunc); // never truncates through a read-only open
        assert(std::string(HostFdopenMode(m)) == "r");
        assert(ParseFopenMode("a+", m) && std::string(HostFdopenMode(m)) == "a+");
        assert(ParseFopenMode("w", m) && std::string(HostFdopenMode(m)) == "w");
    }

    const fs::path root = fs::temp_directory_path() / ("macky_x64_crt_stdio_" + std::to_string(::getpid()));
    const fs::path game = root / "game", save = root / "save";
    fs::create_directories(game / "sub");
    fs::create_directories(save);
    Put(game / "data.bin", "0123456789");
    Put(game / "lines.txt", "alpha\r\nbeta\r\n\r\ngamma");
    Put(game / "ro.txt", "readonly");
    Put(save / "slot1.sav", "SAVEDATA");

    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.path_map.emplace_back("C:\\Game", game.string());
    cfg.path_map.emplace_back("C:\\Save", save.string());
    cfg.writable_prefixes.push_back("C:\\Save");
    Guest g(cfg);

    // ============================== read-only install folder ==============================
    {
        const uint64_t f = g.Fopen("C:\\Game\\data.bin", "rb");
        assert(f != 0);
        assert(g.Fread(f, 4) == "0123");
        assert(g.I("ftell", {f}) == 4);
        assert(g.Call("_ftelli64", {f}) == 4);
        assert(g.I("fseek", {f, 2, 0}) == 0 && g.Fread(f, 3) == "234");
        assert(g.I("fseek", {f, static_cast<uint64_t>(-2), 2}) == 0 && g.Fread(f, 5) == "89");
        assert(g.I("feof", {f}) != 0 && g.I("ferror", {f}) == 0);
        g.Call("clearerr", {f});
        assert(g.I("feof", {f}) == 0);
        assert(g.I("_fseeki64", {f, 1, 0}) == 0 && g.Call("_ftelli64", {f}) == 1);
        assert(g.I("_fseeki64", {f, 5, 1}) == 0 && g.Call("_ftelli64", {f}) == 6);
        assert(g.I("fseek", {f, 0, 7}) == -1 && g.Errno() == 22);   // bad origin
        assert(g.I("fgetc", {f}) == '6');
        assert(g.I("ungetc", {'X', f}) == 'X' && g.I("fgetc", {f}) == 'X' && g.I("fgetc", {f}) == '7');
        assert(g.I("ungetc", {static_cast<uint64_t>(-1), f}) == -1);
        g.Call("rewind", {f});
        assert(g.I("getc", {f}) == '0');
        // fgetpos / fsetpos
        assert(g.I("fgetpos", {f, kPtr}) == 0 && g.R64(kPtr) == 1);
        assert(g.Fread(f, 3) == "123");
        assert(g.I("fsetpos", {f, kPtr}) == 0 && g.Fread(f, 2) == "12");
        // writing to a read-only stream
        assert(g.Fwrite(f, "zz") == 0 && g.Errno() == 9);
        assert(g.I("fclose", {f}) == 0);
        assert(g.I("fclose", {f}) == -1 && g.Errno() == 22);    // already closed: invalid FILE*
        assert(Slurp(game / "data.bin") == "0123456789");
    }

    // ============================== EACCES outside writable_prefixes; the host is not touched ==============================
    {
        const char* modes[] = {"w", "wb", "w+", "a", "a+", "r+", "r+b", "wt", "wx"};
        for (const char* mode : modes) {
            g.SetErrno(0);
            assert(g.Fopen("C:\\Game\\ro.txt", mode) == 0 || std::string(mode) == "wx"); // wx on an existing file: EEXIST (still NULL)
            assert(g.Errno() == (std::string(mode) == "wx" ? 17 : 13));
            g.SetErrno(0);
            assert(g.Wfopen("C:\\Game\\ro.txt", mode) == 0);
            assert(g.Errno() == (std::string(mode) == "wx" ? 17 : 13));
        }
        assert(Slurp(game / "ro.txt") == "readonly");
        // a new file in the install folder (and in a subfolder, and with relative names against the install cwd)
        for (const char* name : {"C:\\Game\\new.txt", "C:\\Game\\sub\\new.txt", "C:\\Game\\sub\\..\\n2.txt", "n3.txt"}) {
            g.SetErrno(0);
            assert(g.Fopen(name, "w") == 0 && g.Errno() == 13);
            g.SetErrno(0);
            assert(g.Fopen(name, "a") == 0 && g.Errno() == 13);
        }
        assert(!fs::exists(game / "new.txt") && !fs::exists(game / "sub" / "new.txt") && !fs::exists(game / "n2.txt") && !fs::exists(game / "n3.txt"));
        // a drive that maps to nothing on the host never gets created either
        g.SetErrno(0);
        assert(g.Fopen("D:\\x.txt", "w") == 0 && (g.Errno() == 13 || g.Errno() == 2));
        assert(g.Fopen("C:\\Windows\\x.txt", "wb") == 0);
        // reading what does not exist
        g.SetErrno(0);
        assert(g.Fopen("C:\\Game\\missing.txt", "r") == 0 && g.Errno() == 2);
        g.SetErrno(0);
        assert(g.Fopen("C:\\Game\\nodir\\missing.txt", "r") == 0 && g.Errno() == 2);
        g.SetErrno(0);
        assert(g.Fopen("C:\\Game\\missing.txt", "r+") == 0 && g.Errno() == 2);   // r+ never creates
        assert(g.Fopen("C:\\Game\\sub", "r") == 0);                              // a directory
        // invalid arguments
        g.SetErrno(0);
        assert(g.Fopen("C:\\Game\\data.bin", "q") == 0 && g.Errno() == 22);
        g.SetErrno(0);
        assert(g.Call("fopen", {0, kMode}) == 0 && g.Errno() == 22);
        assert(g.Fopen("", "r") == 0);
        assert(g.Fopen("C:\\Game\\*.bin", "r") == 0);
        // the read-only open still works on the same file
        const uint64_t f = g.Fopen("C:\\Game\\ro.txt", "r");
        assert(f && g.Fread(f, 100) == "readonly");
        g.Call("fclose", {f});
    }

    // ============================== writable folder: binary, text, append, update ==============================
    {
        uint64_t f = g.Fopen("C:\\Save\\out.bin", "wb");
        assert(f);
        assert(g.Fwrite(f, std::string("a\nb\r\n\0c", 7)) == 7);
        assert(g.I("fputc", {'Z', f}) == 'Z');
        assert(g.I("fputs", {kBuf, f}) == 0);   // kBuf still holds the 7 bytes (up to the first NUL)
        assert(g.I("fclose", {f}) == 0);
        assert(Slurp(save / "out.bin") == std::string("a\nb\r\n\0cZa\nb\r\n", 13));

        // text mode: LF -> CRLF on write, CRLF -> LF on read, Ctrl-Z ends the file
        f = g.Wfopen("C:\\Save\\t.txt", "wt");
        assert(f);
        g.PutA(kBuf, "one\ntwo\n");
        assert(g.I("fputs", {kBuf, f}) == 0);
        assert(g.I("fputc", {'\n', f}) == '\n');
        g.Call("fclose", {f});
        assert(Slurp(save / "t.txt") == "one\r\ntwo\r\n\r\n");
        f = g.Fopen("C:\\Save\\t.txt", "rt");
        assert(f && g.Fread(f, 100) == "one\ntwo\n\n");
        assert(g.I("feof", {f}) != 0);
        g.Call("fclose", {f});
        f = g.Fopen("C:\\Save\\t.txt", "rb");
        assert(f && g.Fread(f, 100) == "one\r\ntwo\r\n\r\n");
        g.Call("fclose", {f});
        Put(save / "ctrlz.txt", "ab\x1a" "cd");
        f = g.Fopen("C:\\Save\\ctrlz.txt", "r");
        assert(f && g.Fread(f, 100) == "ab" && g.I("feof", {f}) != 0);
        g.Call("fclose", {f});

        // fgets / fgetc across a CRLF file in text mode
        f = g.Fopen("C:\\Game\\lines.txt", "r");
        assert(f);
        assert(g.Call("fgets", {kBuf, 100, f}) == kBuf && g.AStr(kBuf) == "alpha\n");
        assert(g.Call("fgets", {kBuf, 3, f}) == kBuf && g.AStr(kBuf) == "be");       // short buffer: no newline yet
        assert(g.Call("fgets", {kBuf, 100, f}) == kBuf && g.AStr(kBuf) == "ta\n");
        assert(g.Call("fgets", {kBuf, 100, f}) == kBuf && g.AStr(kBuf) == "\n");
        assert(g.Call("fgets", {kBuf, 100, f}) == kBuf && g.AStr(kBuf) == "gamma");  // last line without newline
        assert(g.Call("fgets", {kBuf, 100, f}) == 0 && g.I("feof", {f}) != 0);
        assert(g.I("fgetc", {f}) == -1);
        assert(g.Call("fgets", {kBuf, 0, f}) == 0 && g.Errno() == 22);
        g.Call("fclose", {f});
        // the same file in binary keeps the CR
        f = g.Fopen("C:\\Game\\lines.txt", "rb");
        assert(f && g.Call("fgets", {kBuf, 100, f}) == kBuf && g.AStr(kBuf) == "alpha\r\n");
        g.Call("fclose", {f});

        // append, then update
        f = g.Fopen("C:\\Save\\slot1.sav", "ab");
        assert(f && g.Fwrite(f, "+MORE") == 5);
        g.Call("fclose", {f});
        assert(Slurp(save / "slot1.sav") == "SAVEDATA+MORE");
        f = g.Fopen("C:\\Save\\slot1.sav", "r+b");
        assert(f);
        assert(g.Fread(f, 4) == "SAVE");
        assert(g.I("fseek", {f, 0, 1}) == 0);                       // required between a read and a write
        assert(g.Fwrite(f, "d") == 1);
        assert(g.I("fseek", {f, 0, 0}) == 0 && g.Fread(f, 100) == "SAVEdATA+MORE");
        assert(g.I("fflush", {f}) == 0);
        g.Call("fclose", {f});
        assert(Slurp(save / "slot1.sav") == "SAVEdATA+MORE");
        f = g.Fopen("C:\\Save\\slot1.sav", "a+");
        assert(f && g.Fwrite(f, "!") == 1);
        assert(g.I("fseek", {f, 0, 0}) == 0 && g.Fread(f, 100) == "SAVEdATA+MORE!");
        g.Call("fclose", {f});

        // w+ truncates and reads back; wx refuses an existing file
        f = g.Fopen("C:\\Save\\slot1.sav", "w+");
        assert(f && Slurp(save / "slot1.sav").empty());
        assert(g.Fwrite(f, "new") == 3 && g.I("fseek", {f, 0, 0}) == 0 && g.Fread(f, 10) == "new");
        g.Call("fclose", {f});
        g.SetErrno(0);
        assert(g.Fopen("C:\\Save\\slot1.sav", "wx") == 0 && g.Errno() == 17);
        assert(g.Fopen("C:\\Save\\fresh.x", "wx") != 0 && fs::exists(save / "fresh.x"));
        // names are case-insensitive and may use '/'
        f = g.Fopen("c:/save/SLOT1.SAV", "rb");
        assert(f && g.Fread(f, 10) == "new");
        g.Call("fclose", {f});
        // a missing folder is ENOENT, not EACCES
        g.SetErrno(0);
        assert(g.Fopen("C:\\Save\\nodir\\x", "w") == 0 && g.Errno() == 2);
        // a read-only target inside the writable folder
        Put(save / "locked.txt", "ro");
        fs::permissions(save / "locked.txt", fs::perms::owner_read, fs::perm_options::replace);
        g.SetErrno(0);
        assert(g.Fopen("C:\\Save\\locked.txt", "w") == 0 && g.Errno() == 13);
        assert(Slurp(save / "locked.txt") == "ro");
        fs::permissions(save / "locked.txt", fs::perms::owner_all, fs::perm_options::replace);
    }

    // ============================== _s forms, _fsopen, freopen ==============================
    {
        g.PutA(kName, "C:\\Save\\s.txt");
        g.PutA(kMode, "wb");
        assert(g.I("fopen_s", {kPtr, kName, kMode}) == 0 && g.R64(kPtr) != 0);
        const uint64_t f = g.R64(kPtr);
        assert(g.Fwrite(f, "sec") == 3);
        g.Call("fclose", {f});
        g.PutA(kName, "C:\\Game\\s.txt");
        assert(g.I("fopen_s", {kPtr, kName, kMode}) == 13 && g.R64(kPtr) == 0);
        assert(!fs::exists(game / "s.txt"));
        g.PutA(kName, "C:\\Game\\missing.txt");
        g.PutA(kMode, "r");
        assert(g.I("fopen_s", {kPtr, kName, kMode}) == 2 && g.R64(kPtr) == 0);
        assert(g.I("fopen_s", {0, kName, kMode}) == 22);
        g.PutW(kName, "C:\\Save\\s.txt");
        g.PutW(kMode, "rb");
        assert(g.I("_wfopen_s", {kPtr, kName, kMode}) == 0 && g.R64(kPtr) != 0);
        const uint64_t w = g.R64(kPtr);
        assert(g.Fread(w, 10) == "sec");
        g.Call("fclose", {w});
        g.PutW(kName, "C:\\Game\\ro.txt");
        g.PutW(kMode, "a");
        assert(g.I("_wfopen_s", {kPtr, kName, kMode}) == 13 && g.R64(kPtr) == 0);

        g.PutA(kName, "C:\\Save\\s.txt");
        g.PutA(kMode, "rb");
        const uint64_t sh = g.Call("_fsopen", {kName, kMode, 0x40});
        assert(sh && g.Fread(sh, 10) == "sec");
        g.Call("fclose", {sh});
        g.PutW(kName, "C:\\Save\\s.txt");
        g.PutW(kMode, "rb");
        const uint64_t wsh = g.Call("_wfsopen", {kName, kMode, 0x40});
        assert(wsh && g.Fread(wsh, 10) == "sec");
        g.Call("fclose", {wsh});

        // freopen keeps the FILE* address; failure closes the stream
        uint64_t a = g.Fopen("C:\\Save\\s.txt", "rb");
        g.PutA(kName, "C:\\Save\\s2.txt");
        g.PutA(kMode, "wb");
        assert(g.Call("freopen", {kName, kMode, a}) == a);
        assert(g.Fwrite(a, "two") == 3);
        g.Call("fclose", {a});
        assert(Slurp(save / "s2.txt") == "two");
        a = g.Fopen("C:\\Save\\s2.txt", "rb");
        g.PutA(kName, "C:\\Game\\denied.txt");
        g.PutA(kMode, "wb");
        g.SetErrno(0);
        assert(g.Call("freopen", {kName, kMode, a}) == 0 && g.Errno() == 13);
        assert(!fs::exists(game / "denied.txt"));
        assert(g.I("fclose", {a}) == -1);   // the failed freopen already closed it
    }

    // ============================== wide I/O and ccs= ==============================
    {
        g.PutW(kName, "C:\\Save\\u8.txt");
        g.PutW(kMode, "w, ccs=UTF-8");
        assert(g.Call("_wfopen", {kName, kMode}) == 0);   // a comma is not valid in a mode string
        uint64_t f = g.Wfopen("C:\\Save\\u8.txt", "wccs=UTF-8");
        assert(f);
        g.PutW(kBuf, "hi\n\xe9");
        assert(g.I("fputws", {kBuf, f}) == 0);
        assert(g.I("fputwc", {0x20AC, f}) == 0x20AC);
        g.Call("fclose", {f});
        assert(Slurp(save / "u8.txt") == "\xEF\xBB\xBF" "hi\r\n\xC3\xA9\xE2\x82\xAC");
        f = g.Wfopen("C:\\Save\\u8.txt", "rccs=UTF-8");
        assert(f && g.I("fgetwc", {f}) == 'h' && g.I("fgetwc", {f}) == 'i' && g.I("fgetwc", {f}) == '\n');
        assert(g.I("fgetwc", {f}) == 0xE9 && g.I("fgetwc", {f}) == 0x20AC && g.I("fgetwc", {f}) == 0xFFFF && g.I("feof", {f}) != 0);
        g.Call("fclose", {f});
        // a UTF-8 file with a BOM opened as UNICODE switches to UTF-8
        f = g.Wfopen("C:\\Save\\u8.txt", "rccs=UNICODE");
        assert(f && g.I("fgetwc", {f}) == 'h');
        g.Call("fclose", {f});

        f = g.Fopen("C:\\Save\\u16.txt", "wb+ccs=UTF-16LE");
        assert(f == 0);                                        // "b" and ccs= do not mix
        f = g.Fopen("C:\\Save\\u16.txt", "wccs=UTF-16LE");
        assert(f);
        g.PutW(kBuf, "A\n");
        assert(g.I("fputws", {kBuf, f}) == 0);
        g.Call("fclose", {f});
        assert(Slurp(save / "u16.txt") == std::string("\xFF\xFE" "A\0\r\0\n\0", 8));
        f = g.Fopen("C:\\Save\\u16.txt", "rccs=UTF-16LE");
        assert(f && g.Call("fgetws", {kBuf, 10, f}) == kBuf && g.WStr(kBuf) == "A\n");
        assert(g.Call("fgetws", {kBuf, 10, f}) == 0);
        g.Call("fclose", {f});

        // ANSI stream, wide calls: each unit is one byte
        f = g.Wfopen("C:\\Save\\ansi.bin", "wb");
        g.PutW(kBuf, "abc");
        assert(g.I("fputws", {kBuf, f}) == 0);
        g.Call("fclose", {f});
        assert(Slurp(save / "ansi.bin") == "abc");
        f = g.Wfopen("C:\\Save\\ansi.bin", "rb");
        assert(g.I("fgetwc", {f}) == 'a' && g.I("ungetwc", {'Q', f}) == 'Q' && g.I("fgetwc", {f}) == 'Q' && g.I("getwc", {f}) == 'b');
        g.Call("fclose", {f});
    }

    // ============================== standard streams ==============================
    {
        const uint64_t in = g.Call("__acrt_iob_func", {0}), out = g.Call("__acrt_iob_func", {1}), err = g.Call("__acrt_iob_func", {2});
        assert(in && out && err && in != out && out != err && in != err);
        assert(g.Call("__acrt_iob_func", {1}) == out && g.Call("__acrt_iob_func", {0}) == in);   // stable
        assert(g.Call("__acrt_iob_func", {3}) == 0 && g.Errno() == 22);
        assert(g.I("_fileno", {in}) == 0 && g.I("_fileno", {out}) == 1 && g.I("_fileno", {err}) == 2);
        assert(g.I("fgetc", {in}) == -1 && g.I("feof", {in}) != 0);       // no stdin: end of file at once
        assert(g.I("_isatty", {1}) == 0 && g.I("_isatty", {77}) == 0 && g.Errno() == 9);
        assert(g.Call("_get_osfhandle", {1}) == ~1ull);                     // -2: no console
        assert(g.Call("_get_osfhandle", {77}) == kErr);
        g.PutA(kBuf, "[stdio test: stdout line]\n");
        assert(g.I("fputs", {kBuf, out}) == 0 && g.I("fputc", {'.', err}) == '.' && g.I("fputc", {'\n', err}) == '\n');
        g.PutA(kBuf, "[stdio test: puts]");
        assert(g.I("puts", {kBuf}) == 0);
        assert(g.I("fflush", {0}) == 0 && g.I("fflush", {out}) == 0);

        // vfprintf writes to a real stream, both forms
        const uint64_t f = g.Fopen("C:\\Save\\pf.txt", "w");
        g.PutA(kFmt, "n=%d s=%s");
        g.PutA(kBuf, "str");
        uint64_t slots[2] = {42, kBuf};
        g.ex.WriteMem(kVa, slots, sizeof slots);
        assert(g.I("__stdio_common_vfprintf", {0, f, kFmt, 0, kVa}) == 10);
        g.PutW(kFmt, "w=%d");
        uint64_t one[1] = {7};
        g.ex.WriteMem(kVa, one, sizeof one);
        assert(g.I("__stdio_common_vfwprintf", {0, f, kFmt, 0, kVa}) == 3);
        g.Call("fclose", {f});
        assert(Slurp(save / "pf.txt") == "n=42 s=strw=7");
        // and to an unknown (never opened) address it still reports the length, as the printf module always did
        g.PutA(kFmt, "n=%d s=%s");
        g.ex.WriteMem(kVa, slots, sizeof slots);
        assert(g.I("__stdio_common_vfprintf", {0, 0x1000, kFmt, 0, kVa}) == 10);
    }

    // ============================== setvbuf / buffer pointers / fcloseall ==============================
    {
        const uint64_t f = g.Fopen("C:\\Save\\vb.txt", "wb");
        assert(g.I("setvbuf", {f, 0, 0, 4096}) == 0);
        assert(g.I("setvbuf", {f, 0, 4, 0}) == 0);
        assert(g.I("setvbuf", {f, 0, 9, 0}) == -1 && g.Errno() == 22);
        assert(g.I("setvbuf", {f, 0, 0, 1}) == -1);
        g.Call("setbuf", {f, 0});
        assert(g.I("_get_stream_buffer_pointers", {f, kPtr, kPtr + 8, kPtr + 16}) == 0 && g.R64(kPtr) != 0);
        assert(g.Fwrite(f, "x") == 1);
        const uint64_t g2 = g.Fopen("C:\\Save\\vb2.txt", "wb");
        assert(g2 && g.Call("_fcloseall", {}) >= 2);   // also the "wx" stream left open above
        assert(g.Call("_fcloseall", {}) == 0);
        assert(Slurp(save / "vb.txt") == "x");
        assert(g.I("fflush", {f}) == -1);
    }

    // ============================== descriptors ==============================
    {
        g.PutA(kName, "C:\\Save\\fd.bin");
        const int fd = g.I("_open", {kName, 0x1 | 0x100 | 0x200 | 0x8000, 0x80});   // _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY
        assert(fd >= 3);
        g.PutBytes(kBuf, "hello fd");
        assert(g.I("_write", {static_cast<uint64_t>(fd), kBuf, 8}) == 8);
        assert(g.I("_read", {static_cast<uint64_t>(fd), kBuf, 4}) == -1 && g.Errno() == 9);   // write-only
        assert(g.I("_commit", {static_cast<uint64_t>(fd)}) == 0);
        assert(g.I("_close", {static_cast<uint64_t>(fd)}) == 0);
        assert(Slurp(save / "fd.bin") == "hello fd");
        assert(g.I("_close", {static_cast<uint64_t>(fd)}) == -1 && g.Errno() == 9);

        const int rw = g.I("_open", {kName, 2 | 0x8000, 0});
        assert(rw >= 3);
        assert(g.I("_read", {static_cast<uint64_t>(rw), kOut, 100}) == 8 && g.Bytes(kOut, 8) == "hello fd");
        assert(g.I("_read", {static_cast<uint64_t>(rw), kOut, 100}) == 0);
        assert(g.I("_chsize_s", {static_cast<uint64_t>(rw), 5}) == 0);
        assert(Slurp(save / "fd.bin") == "hello");
        assert(g.I("_setmode", {static_cast<uint64_t>(rw), 0x4000}) == 0x8000);
        assert(g.I("_setmode", {static_cast<uint64_t>(rw), 0x8000}) == 0x4000);
        assert(g.I("_setmode", {static_cast<uint64_t>(rw), 0x1234}) == -1);
        assert(g.I("_isatty", {static_cast<uint64_t>(rw)}) == 0);
        assert(g.Call("_get_osfhandle", {static_cast<uint64_t>(rw)}) == kErr);   // no kernel32 handle behind a CRT fd
        assert(g.I("_close", {static_cast<uint64_t>(rw)}) == 0);
        assert(g.I("_chsize_s", {static_cast<uint64_t>(rw), 1}) == 9);

        // a FILE* has a descriptor too, and it is the lowest free one
        const uint64_t f = g.Fopen("C:\\Save\\fd.bin", "rb");
        const int ffd = g.I("_fileno", {f});
        assert(ffd >= 3);
        assert(g.I("_read", {static_cast<uint64_t>(ffd), kOut, 2}) == 2 && g.Bytes(kOut, 2) == "he");
        assert(g.Fread(f, 3) == "llo");
        g.Call("fclose", {f});
        assert(g.I("_read", {static_cast<uint64_t>(ffd), kOut, 2}) == -1);

        // outside writable_prefixes: -1 / EACCES, nothing created
        g.PutA(kName, "C:\\Game\\fdnew.bin");
        g.SetErrno(0);
        assert(g.I("_open", {kName, 1 | 0x100, 0x80}) == -1 && g.Errno() == 13);
        g.PutA(kName, "C:\\Game\\ro.txt");
        g.SetErrno(0);
        assert(g.I("_open", {kName, 2, 0}) == -1 && g.Errno() == 13);
        assert(g.I("_open", {kName, 1 | 0x200, 0}) == -1 && g.Errno() == 13);
        assert(!fs::exists(game / "fdnew.bin") && Slurp(game / "ro.txt") == "readonly");
        const int ro = g.I("_open", {kName, 0, 0});    // read-only is fine anywhere
        assert(ro >= 3 && g.I("_read", {static_cast<uint64_t>(ro), kOut, 100}) == 8);
        assert(g.I("_write", {static_cast<uint64_t>(ro), kBuf, 1}) == -1 && g.Errno() == 9);
        g.Call("_close", {static_cast<uint64_t>(ro)});

        // _sopen_s / _wsopen_s
        g.PutA(kName, "C:\\Save\\fd.bin");
        assert(g.I("_sopen_s", {kPtr, kName, 0, 0x40, 0}) == 0 && static_cast<int32_t>(g.R32(kPtr)) >= 3);
        g.Call("_close", {g.R32(kPtr)});
        g.PutW(kName, "C:\\Game\\fdnew2.bin");
        assert(g.I("_wsopen_s", {kPtr, kName, 1 | 0x100, 0x40, 0x80}) == 13 && static_cast<int32_t>(g.R32(kPtr)) == -1);
        g.PutW(kName, "C:\\Game\\missing.bin");
        assert(g.I("_wsopen_s", {kPtr, kName, 0, 0x40, 0}) == 2 && static_cast<int32_t>(g.R32(kPtr)) == -1);
        assert(!fs::exists(game / "fdnew2.bin"));
        // _open_osfhandle with no kernel32 file handle: EBADF
        g.SetErrno(0);
        assert(g.I("_open_osfhandle", {0x1234, 0}) == -1 && g.Errno() == 9);
    }

    // ============================== scanf engines ==============================
    {
        // sscanf("12 abc 3.5 0x1F -7 z", "%d %s %lf %i %hd %c")
        g.PutA(kBuf, "12 abc 3.5 0x1F -7 z");
        g.PutA(kFmt, "%d %s %lf %i %hd %c");
        const uint64_t dst[6] = {kOut, kOut + 0x10, kOut + 0x30, kOut + 0x40, kOut + 0x50, kOut + 0x60};
        g.ex.WriteMem(kPtr, dst, sizeof dst);
        assert(g.I("__stdio_common_vsscanf", {0, kBuf, ~0ull, kFmt, 0, kPtr}) == 6);
        assert(g.R32(kOut) == 12 && g.AStr(kOut + 0x10) == "abc");
        double d = 0;
        g.ex.ReadMem(kOut + 0x30, &d, 8);
        assert(d == 3.5 && g.R32(kOut + 0x40) == 0x1F);
        uint16_t h = 0;
        g.ex.ReadMem(kOut + 0x50, &h, 2);
        assert(static_cast<int16_t>(h) == -7 && g.Bytes(kOut + 0x60, 1) == "z");
        // partial matches, suppression, widths, %n, %[ ]
        g.PutA(kBuf, "7,x");
        g.PutA(kFmt, "%d,%d");
        g.ex.WriteMem(kPtr, dst, sizeof dst);
        assert(g.I("__stdio_common_vsscanf", {0, kBuf, ~0ull, kFmt, 0, kPtr}) == 1);
        g.PutA(kBuf, "");
        assert(g.I("__stdio_common_vsscanf", {0, kBuf, ~0ull, kFmt, 0, kPtr}) == -1);       // input failure before the first conversion
        g.PutA(kBuf, "12345 rest");
        g.PutA(kFmt, "%*2d%3d%n %[a-z]");
        const uint64_t d2[3] = {kOut, kOut + 0x10, kOut + 0x20};
        g.ex.WriteMem(kPtr, d2, sizeof d2);
        assert(g.I("__stdio_common_vsscanf", {0, kBuf, ~0ull, kFmt, 0, kPtr}) == 2);        // %n is not counted
        assert(g.R32(kOut) == 345 && g.R32(kOut + 0x10) == 5 && g.AStr(kOut + 0x20) == "rest");
        g.PutA(kBuf, "abc123");
        g.PutA(kFmt, "%[^0-9]%u");
        g.ex.WriteMem(kPtr, d2, sizeof d2);
        assert(g.I("__stdio_common_vsscanf", {0, kBuf, ~0ull, kFmt, 0, kPtr}) == 2 && g.AStr(kOut) == "abc" && g.R32(kOut + 0x10) == 123);
        // a bounded buffer count
        g.PutA(kBuf, "1234");
        g.PutA(kFmt, "%d");
        g.ex.WriteMem(kPtr, d2, sizeof d2);
        assert(g.I("__stdio_common_vsscanf", {0, kBuf, 2, kFmt, 0, kPtr}) == 1 && g.R32(kOut) == 12);
        // secure %s: the size follows the pointer; too small -> empty string, ERANGE
        g.PutA(kBuf, "toolong");
        g.PutA(kFmt, "%s");
        const uint64_t sec[2] = {kOut, 4};
        g.ex.WriteMem(kPtr, sec, sizeof sec);
        g.SetErrno(0);
        assert(g.I("__stdio_common_vsscanf", {1, kBuf, ~0ull, kFmt, 0, kPtr}) == -1 && g.Errno() == 34 && g.AStr(kOut).empty());
        // 64-bit and unsigned conversions, hex float-free
        g.PutA(kBuf, "-9000000000 ff");
        g.PutA(kFmt, "%lld %x");
        g.ex.WriteMem(kPtr, d2, sizeof d2);
        assert(g.I("__stdio_common_vsscanf", {0, kBuf, ~0ull, kFmt, 0, kPtr}) == 2);
        assert(static_cast<int64_t>(g.R64(kOut)) == -9000000000ll && g.R32(kOut + 0x10) == 0xFF);
        // wide
        g.PutW(kBuf, "9 wide");
        g.PutW(kFmt, "%d %s");
        g.ex.WriteMem(kPtr, d2, sizeof d2);
        assert(g.I("__stdio_common_vswscanf", {0, kBuf, ~0ull, kFmt, 0, kPtr}) == 2 && g.R32(kOut) == 9 && g.WStr(kOut + 0x10) == "wide");
        // fscanf over a file stream (text mode, CRLF), then a literal mismatch
        Put(save / "sc.txt", "5 six\r\n7.25\r\nzz");
        const uint64_t f = g.Fopen("C:\\Save\\sc.txt", "r");
        g.PutA(kFmt, "%d %s %f");
        const uint64_t d3[3] = {kOut, kOut + 0x10, kOut + 0x20};
        g.ex.WriteMem(kPtr, d3, sizeof d3);
        assert(g.I("__stdio_common_vfscanf", {0, f, kFmt, 0, kPtr}) == 3);
        float fl = 0;
        g.ex.ReadMem(kOut + 0x20, &fl, 4);
        assert(g.R32(kOut) == 5 && g.AStr(kOut + 0x10) == "six" && fl == 7.25f);
        g.PutA(kFmt, "%d");
        assert(g.I("__stdio_common_vfscanf", {0, f, kFmt, 0, kPtr}) == 0);   // "zz" is not a number...
        assert(g.I("fgetc", {f}) == 'z');                                    // ...and was left unread
        g.Call("fclose", {f});
    }

    // ============================== temporary names ==============================
    {
        assert(g.I("tmpnam_s", {kBuf, 260}) == 0);
        const std::string n1 = g.AStr(kBuf);
        assert(n1.rfind("C:\\Save\\", 0) == 0);
        assert(g.I("tmpnam_s", {kBuf, 260}) == 0 && g.AStr(kBuf) != n1);
        assert(g.I("tmpnam_s", {kBuf, 3}) == 34 && g.AStr(kBuf).empty());
        assert(g.I("tmpnam_s", {0, 10}) == 22);
        // the name can be opened for writing (it lives inside the writable folder)
        const uint64_t f = g.Fopen(n1, "wb");
        assert(f);
        g.Call("fclose", {f});
        g.PutA(kName, "C:\\Save");
        g.PutA(kMode, "pre");
        const uint64_t t = g.Call("_tempnam", {kName, kMode});
        assert(t && g.AStr(t).rfind("C:\\Save\\pre", 0) == 0);
        const uint64_t t2 = g.Call("_tempnam", {0, 0});
        assert(t2 && g.AStr(t2).rfind("C:\\Save\\", 0) == 0);
    }

    // ============================== invalid FILE* ==============================
    {
        g.SetErrno(0);
        assert(g.I("fgetc", {0x123456}) == -1 && g.Errno() == 22);
        assert(g.I("feof", {0}) == 0);
        assert(g.Call("fread", {kBuf, 1, 1, 0x999}) == 0);
        assert(g.I("_fileno", {0}) == -1);
        assert(g.I("fflush", {0x999}) == -1);
    }

    fs::permissions(save / "locked.txt", fs::perms::owner_all, fs::perm_options::replace);
    fs::remove_all(root);
    std::puts("test_x64_crt_stdio: ok");
    return 0;
}
