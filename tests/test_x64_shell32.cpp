// x64 shims: shell32 (CommandLineToArgvW, known folders, CSIDL folders, ShellExecute) and ole32 CoTaskMem*.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_shell32.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;
using macky::shell32::CommandLineToArgv;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kCmd = kData + 0x100, kNum = kData + 0x800, kOut = kData + 0x808, kGuid = kData + 0x820, kBuf = kData + 0x1000;

std::u16string W(const char* s) { std::u16string w; for (; *s; ++s) w.push_back(static_cast<unsigned char>(*s)); return w; }
std::string N(const std::u16string& w) { std::string s; for (char16_t c : w) s.push_back(static_cast<char>(c)); return s; }
std::vector<std::string> Args(const char* cmd) {
    std::vector<std::string> v;
    for (const auto& a : CommandLineToArgv(W(cmd), W("C:\\Game\\game.exe"))) v.push_back(N(a));
    return v;
}
using V = std::vector<std::string>;

struct Guest {
    X64HybridExecutor ex;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint32_t Err() { return static_cast<uint32_t>(Call("kernel32.dll", "GetLastError", {})); }
    void PutW(uint64_t va, const std::string& s) {
        std::vector<uint16_t> w;
        for (unsigned char c : s) w.push_back(c);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), w.size() * 2));
    }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    std::string WStr(uint64_t va) {
        std::string s;
        for (;; va += 2) { uint16_t c = 0; assert(ex.ReadMem(va, &c, 2)); if (!c) return s; s.push_back(static_cast<char>(c)); }
    }
    // Writes a GUID in memory layout.
    void PutGuid(uint32_t d1, uint16_t d2, uint16_t d3, std::initializer_list<uint8_t> d4) {
        uint8_t raw[16];
        std::memcpy(raw, &d1, 4); std::memcpy(raw + 4, &d2, 2); std::memcpy(raw + 6, &d3, 2);
        std::copy(d4.begin(), d4.end(), raw + 8);
        assert(ex.WriteMem(kGuid, raw, 16));
    }
    std::vector<std::string> Argv(const std::string& cmd, uint64_t* blk = nullptr) {
        PutW(kCmd, cmd);
        const uint64_t p = Call("shell32.dll", "CommandLineToArgvW", {kCmd, kNum});
        assert(p);
        if (blk) *blk = p;
        std::vector<std::string> v;
        const uint32_t n = R32(kNum);
        for (uint32_t i = 0; i < n; ++i) v.push_back(WStr(R64(p + 8 * i)));
        assert(R64(p + 8 * n) == 0); // NULL-terminated
        return v;
    }
    // SHGetKnownFolderPath for the GUID at kGuid: HRESULT, path (empty on failure) and the CoTaskMem pointer.
    uint32_t Known(std::string& path, uint64_t* blk = nullptr) {
        ex.WriteU64(kOut, 0xDEADBEEF);
        const uint32_t hr = static_cast<uint32_t>(Call("shell32.dll", "SHGetKnownFolderPath", {kGuid, 0, 0, kOut}));
        const uint64_t p = R64(kOut);
        if (blk) *blk = p;
        path = hr == 0 ? WStr(p) : "";
        if (hr != 0) assert(p == 0);
        return hr;
    }
};

} // namespace

int main() {
    // ---- parser: argv[0] -----------------------------------------------------------------------------------------
    assert(Args("") == V{"C:\\Game\\game.exe"});
    assert(Args("prog") == V{"prog"});
    assert(Args("prog a b") == (V{"prog", "a", "b"}));
    assert(Args("\"C:\\Program Files\\g.exe\" x") == (V{"C:\\Program Files\\g.exe", "x"}));
    assert(Args("\"C:\\dir\\\" x") == (V{"C:\\dir\\", "x"})); // no escapes in argv[0]: the backslash stays, the quote closes
    assert(Args("\"\"") == V{""});
    assert(Args(" a") == (V{"", "a"})); // leading blank: empty argv[0]
    assert(Args("\"prog\"") == V{"prog"});

    // ---- parser: arguments ---------------------------------------------------------------------------------------
    assert(Args("p a   b\tc") == (V{"p", "a", "b", "c"}));
    assert(Args("p   ") == V{"p"});
    assert(Args("p \"a b\" c") == (V{"p", "a b", "c"}));
    assert(Args("p a\"b c\"d e") == (V{"p", "ab cd", "e"}));
    assert(Args("p \"\"") == (V{"p", ""}));
    assert(Args("p \"abc\" d e") == (V{"p", "abc", "d", "e"}));
    // backslashes: 2n + quote -> n backslashes, quote toggles; 2n+1 + quote -> n backslashes + literal quote
    assert(Args("p a\\\\\\\\b") == (V{"p", "a\\\\\\\\b"}));          // not before a quote: literal
    assert(Args("p \"a\\\\b c\" d") == (V{"p", "a\\\\b c", "d"}));
    assert(Args("p \\\"x") == (V{"p", "\"x"}));                      // \" -> "
    assert(Args("p \\\\\"a b\" c") == (V{"p", "\\a b", "c"}));       // \\" -> \ + toggle
    assert(Args("p \\\\\\\"a") == (V{"p", "\\\"a"}));                // \\\" -> \"
    assert(Args("p \"C:\\dir\\\\\" x") == (V{"p", "C:\\dir\\", "x"})); // "C:\dir\\" -> C:\dir\ (toggle off)
    assert(Args("p \"C:\\dir\\\" x") == (V{"p", "C:\\dir\" x"}));     // "C:\dir\" x -> quote escaped, run never closes
    assert(Args("p \"a\"\"b\"") == (V{"p", "a\"b"}));                // "" inside quotes -> literal quote
    assert(Args("p \"a b\"\" c\"") == (V{"p", "a b\" c"}));
    assert(Args("p \"\"\"hi\"\"\"") == (V{"p", "\"hi\""}));
    assert(Args("p a\\") == (V{"p", "a\\"}));                         // trailing backslash
    assert(Args("p -x=\"a b\" --y") == (V{"p", "-x=a b", "--y"}));

    // ---- guest: CommandLineToArgvW + LocalFree ------------------------------------------------------------------
    Guest g;
    {
        uint64_t blk = 0;
        const auto v = g.Argv("\"C:\\Game\\g.exe\" -win \"my save\" \\\"q", &blk);
        assert((v == V{"C:\\Game\\g.exe", "-win", "my save", "\"q"}));
        // one contiguous block: pointer table first, strings right after it
        assert(g.R64(blk) == blk + 8 * 5);
        assert(g.R64(blk + 8) == g.R64(blk) + 2 * (v[0].size() + 1));
        assert(g.ex.HeapSize(blk) != ~0ull);
        assert(g.Call("kernel32.dll", "LocalFree", {blk}) == 0); // released as a whole
        assert(g.ex.HeapSize(blk) == ~0ull);
    }
    {
        uint64_t blk = 0;
        const auto v = g.Argv("", &blk);
        assert(v == V{"C:\\Game\\game.exe"} && g.R32(kNum) == 1);
        assert(g.Call("kernel32.dll", "LocalFree", {blk}) == 0);
        // lpCmdLine == NULL behaves like the empty line
        const uint64_t p = g.Call("shell32.dll", "CommandLineToArgvW", {0, kNum});
        assert(p && g.R32(kNum) == 1 && g.WStr(g.R64(p)) == "C:\\Game\\game.exe");
        assert(g.Call("kernel32.dll", "HeapFree", {g.Call("kernel32.dll", "GetProcessHeap", {}), 0, p}) & 1);
    }
    {
        g.PutW(kCmd, "a b");
        g.ex.WriteU32(kNum, 0x77);
        assert(g.Call("shell32.dll", "CommandLineToArgvW", {kCmd, 0}) == 0 && g.Err() == 87);
    }

    // ---- guest: SHGetKnownFolderPath ----------------------------------------------------------------------------
    std::string path;
    uint64_t blk = 0;
    g.PutGuid(0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7});
    assert(g.Known(path, &blk) == 0 && path == "C:\\Users\\macky\\Documents");
    g.Call("ole32.dll", "CoTaskMemFree", {blk});
    assert(g.ex.HeapSize(blk) == ~0ull);
    g.PutGuid(0xF1B32785, 0x6FBA, 0x4FCF, {0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91});
    assert(g.Known(path, &blk) == 0 && path == "C:\\Users\\macky\\AppData\\Local");
    assert(g.Call("kernel32.dll", "LocalFree", {blk}) == 0); // the same block works with LocalFree
    g.PutGuid(0x3EB685DB, 0x65F9, 0x4CF6, {0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D});
    assert(g.Known(path) == 0 && path == "C:\\Users\\macky\\AppData\\Roaming");
    g.PutGuid(0x4C5C32FF, 0xBB9D, 0x43B0, {0xB5, 0xB4, 0x2D, 0x72, 0xE5, 0x4E, 0xAA, 0xA4});
    assert(g.Known(path) == 0 && path == "C:\\Users\\macky\\Saved Games");
    g.PutGuid(0x5E6C858F, 0x0E22, 0x4760, {0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73});
    assert(g.Known(path) == 0 && path == "C:\\Users\\macky");
    g.PutGuid(0x62AB5D82, 0xFDC1, 0x4DC3, {0xA9, 0xDD, 0x07, 0x0D, 0x1D, 0x49, 0x5D, 0x97});
    assert(g.Known(path) == 0 && path == "C:\\ProgramData");
    g.PutGuid(0xB4BFCC3A, 0xDB2C, 0x424C, {0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41});
    assert(g.Known(path) == 0 && path == "C:\\Users\\macky\\Desktop");
    // unknown GUID -> HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), *ppszPath = NULL
    g.PutGuid(0x12345678, 0x1111, 0x2222, {1, 2, 3, 4, 5, 6, 7, 8});
    assert(g.Known(path) == 0x80070002);
    // bad arguments
    assert((g.Call("shell32.dll", "SHGetKnownFolderPath", {kGuid, 0, 0, 0}) & 0xFFFFFFFF) == 0x80070057);
    assert((g.Call("shell32.dll", "SHGetKnownFolderPath", {0, 0, 0, kOut}) & 0xFFFFFFFF) == 0x80070057);

    // ---- guest: CSIDL family ------------------------------------------------------------------------------------
    auto folder_w = [&](uint32_t csidl, std::string& out) {
        const uint32_t hr = static_cast<uint32_t>(g.Call("shell32.dll", "SHGetFolderPathW", {0, csidl, 0, 0, kBuf}));
        if (hr == 0) out = g.WStr(kBuf);
        return hr;
    };
    assert(folder_w(0x05, path) == 0 && path == "C:\\Users\\macky\\Documents");
    assert(folder_w(0x1C | 0x8000, path) == 0 && path == "C:\\Users\\macky\\AppData\\Local"); // CSIDL_FLAG_CREATE ignored
    assert(folder_w(0x1A, path) == 0 && path == "C:\\Users\\macky\\AppData\\Roaming");
    assert(folder_w(0x23, path) == 0 && path == "C:\\ProgramData");
    assert(folder_w(0x28, path) == 0 && path == "C:\\Users\\macky");
    assert(folder_w(0x7F, path) == 0x80070057);
    assert((g.Call("shell32.dll", "SHGetFolderPathW", {0, 5, 0, 0, 0}) & 0xFFFFFFFF) == 0x80070057);
    assert(g.Call("shell32.dll", "SHGetFolderPathA", {0, 0x1C, 0, 0, kBuf}) == 0 && g.ex.ReadCString(kBuf) == "C:\\Users\\macky\\AppData\\Local");
    assert(g.Call("shell32.dll", "SHGetSpecialFolderPathW", {0, kBuf, 0x05, 0}) == 1 && g.WStr(kBuf) == "C:\\Users\\macky\\Documents");
    assert(g.Call("shell32.dll", "SHGetSpecialFolderPathA", {0, kBuf, 0x10, 1}) == 1 && g.ex.ReadCString(kBuf) == "C:\\Users\\macky\\Desktop");
    assert(g.Call("shell32.dll", "SHGetSpecialFolderPathW", {0, kBuf, 0x7F, 0}) == 0);
    assert(g.Call("shell32.dll", "SHGetSpecialFolderPathW", {0, 0, 0x05, 0}) == 0);

    // ---- CoTaskMem*, ShellExecute -------------------------------------------------------------------------------
    const uint64_t m = g.Call("ole32.dll", "CoTaskMemAlloc", {24});
    assert(m && g.ex.HeapSize(m) >= 24);
    const uint64_t m2 = g.Call("ole32.dll", "CoTaskMemRealloc", {m, 4096});
    assert(m2 && g.ex.HeapSize(m2) >= 4096);
    g.Call("ole32.dll", "CoTaskMemFree", {m2});
    g.Call("ole32.dll", "CoTaskMemFree", {0});
    assert(g.Call("shell32.dll", "ShellExecuteW", {0, 0, kCmd, 0, 0, 1}) <= 32);

    // ---- SHGetKnownFolderIDList, SHGetPathFromIDList{A,W}, ILFree (#155) ----------------------------------------
    g.PutGuid(0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7});
    g.ex.WriteU64(kOut, 0);
    assert(g.Call("shell32.dll", "SHGetKnownFolderIDList", {kGuid, 0, 0, kOut}) == 0);
    const uint64_t pidl = g.R64(kOut);
    assert(pidl != 0);
    assert(g.Call("shell32.dll", "SHGetPathFromIDListA", {pidl, kBuf}) == 1 && g.ex.ReadCString(kBuf) == "C:\\Users\\macky\\Documents");
    assert(g.Call("shell32.dll", "SHGetPathFromIDListW", {pidl, kBuf}) == 1 && g.WStr(kBuf) == "C:\\Users\\macky\\Documents");
    g.Call("shell32.dll", "#155", {pidl});
    assert(g.ex.HeapSize(pidl) == ~0ull);
    assert(g.Call("shell32.dll", "SHFileOperationW", {0}) == 0x75);
    assert((g.Call("shell32.dll", "SHOpenFolderAndSelectItems", {0, 0, 0, 0}) & 0xFFFFFFFF) == 0x80004001u);

    std::puts("[x64_shell32] CommandLineToArgvW + LocalFree, known folders, PIDLs, CSIDL, CoTaskMem OK");
    return 0;
}
