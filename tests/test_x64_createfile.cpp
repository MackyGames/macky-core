// x64 shims: CreateFileA/W, ReadFile, GetFileSize[Ex], SetFilePointer[Ex] over the read-only host view.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kName = kData + 0x100, kOut = kData + 0x800, kBuf = kData + 0x1000;
constexpr uint64_t kInvalid = 0xFFFFFFFFFFFFFFFFull;

struct Guest {
    X64HybridExecutor ex;
    explicit Guest(const std::string& host_dir) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        cfg.path_map.emplace_back("C:\\Game", host_dir);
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
    void PutA(const std::string& s) { assert(ex.WriteMem(kName, s.c_str(), s.size() + 1)); }
    void PutW(const std::string& s) {
        std::vector<uint16_t> w;
        for (unsigned char c : s) w.push_back(c);
        w.push_back(0);
        assert(ex.WriteMem(kName, w.data(), w.size() * 2));
    }
    uint64_t OpenA(const std::string& n, uint32_t access = 0x80000000u, uint32_t disp = 3, uint32_t flags = 0x80) {
        PutA(n);
        return Call("CreateFileA", {kName, access, 1, 0, disp, flags, 0});
    }
    uint64_t OpenW(const std::string& n, uint32_t access = 0x80000000u, uint32_t disp = 3, uint32_t flags = 0x80) {
        PutW(n);
        return Call("CreateFileW", {kName, access, 1, 0, disp, flags, 0});
    }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    std::string Mem(uint64_t va, size_t n) { std::string s(n, 0); assert(ex.ReadMem(va, s.data(), n)); return s; }
};

} // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "macky_x64_createfile_test";
    fs::remove_all(dir);
    fs::create_directories(dir / "sub");
    { std::ofstream(dir / "data.bin", std::ios::binary) << "0123456789"; }
    Guest g(dir.string());

    // existing file through the A and W variants, read with ReadFile, closed
    for (const bool wide : {false, true}) {
        const uint64_t h = wide ? g.OpenW("C:\\Game\\data.bin") : g.OpenA("C:\\Game\\DATA.BIN");
        assert(h != kInvalid && h != 0);
        assert(g.Call("GetFileSizeEx", {h, kOut}) == 1 && g.R32(kOut) == 10);
        assert(g.Call("ReadFile", {h, kBuf, 4, kOut, 0}) == 1 && g.R32(kOut) == 4 && g.Mem(kBuf, 4) == "0123");
        assert(g.Call("ReadFile", {h, kBuf, 100, kOut, 0}) == 1 && g.R32(kOut) == 6 && g.Mem(kBuf, 6) == "456789"); // position advanced
        assert(g.Call("ReadFile", {h, kBuf, 4, kOut, 0}) == 1 && g.R32(kOut) == 0); // EOF
        assert(g.Call("SetFilePointer", {h, 2, 0, 0}) == 2);
        assert(g.Call("ReadFile", {h, kBuf, 3, kOut, 0}) == 1 && g.Mem(kBuf, 3) == "234");
        assert(g.Call("SetFilePointerEx", {h, static_cast<uint64_t>(-2), kOut, 2}) == 1 && g.R32(kOut) == 8);
        assert(g.Call("GetFileSize", {h, 0}) == 10);
        assert(g.Call("CloseHandle", {h}) == 1);
        assert(g.Call("CloseHandle", {h}) == 0); // already closed
    }
    // relative name resolves against the current directory (the folder of module_path)
    { const uint64_t h = g.OpenA("data.bin"); assert(h != kInvalid); g.Call("CloseHandle", {h}); }

    // missing file / missing folder
    assert(g.OpenA("C:\\Game\\nope.bin") == kInvalid && g.Err() == 2);
    assert(g.OpenW("C:\\Game\\nope.bin") == kInvalid && g.Err() == 2);
    assert(g.OpenA("C:\\Game\\nodir\\x.bin") == kInvalid && g.Err() == 3);
    // NULL and empty names
    assert(g.Call("CreateFileA", {0, 0x80000000u, 1, 0, 3, 0x80, 0}) == kInvalid && g.Err() == 3);
    assert(g.Call("CreateFileW", {0, 0x80000000u, 1, 0, 3, 0x80, 0}) == kInvalid && g.Err() == 3);
    assert(g.OpenA("") == kInvalid && g.Err() == 3);
    // dispositions / rights on the read-only view
    assert(g.OpenA("C:\\Game\\data.bin", 0x80000000u, 1) == kInvalid && g.Err() == 80);
    assert(g.OpenA("C:\\Game\\data.bin", 0x40000000u, 3) == kInvalid && g.Err() == 5);
    assert(g.OpenA("C:\\Game\\data.bin", 0x80000000u, 2) == kInvalid && g.Err() == 5);
    assert(g.OpenA("C:\\Game\\data.bin", 0x80000000u, 9) == kInvalid && g.Err() == 87);
    { const uint64_t h = g.OpenA("C:\\Game\\data.bin", 0x80000000u, 4); assert(h != kInvalid && g.Err() == 183); g.Call("CloseHandle", {h}); }
    // directories need FILE_FLAG_BACKUP_SEMANTICS
    assert(g.OpenA("C:\\Game\\sub") == kInvalid && g.Err() == 5);
    { const uint64_t h = g.OpenA("C:\\Game\\sub", 0x80000000u, 3, 0x02000000u); assert(h != kInvalid); g.Call("CloseHandle", {h}); }
    // NUL reads empty
    { const uint64_t h = g.OpenA("NUL"); assert(h != kInvalid); assert(g.Call("ReadFile", {h, kBuf, 4, kOut, 0}) == 1 && g.R32(kOut) == 0); g.Call("CloseHandle", {h}); }

    fs::remove_all(dir);
    std::puts("test_x64_createfile OK");
    return 0;
}
