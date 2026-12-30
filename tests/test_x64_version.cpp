// x64 shims: the version.dll family (GetFileVersionInfoSize[Ex], GetFileVersionInfo[Ex], VerQueryValue), A and W,
// against a synthetic PE32+ with an RT_VERSION resource, a PE without one, a non-PE file and the synthetic system DLLs.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_version.hpp"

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

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kName = kData + 0x100, kSub = kData + 0x600, kOutPtr = kData + 0x800, kOutLen = kData + 0x808,
                   kHandle = kData + 0x810, kBuf = kData + 0x1000;

void P16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(x & 0xFF); v.push_back(x >> 8); }
void P32(std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i))); }
void Pad(std::vector<uint8_t>& v) { while (v.size() % 4) v.push_back(0); }
size_t Open(std::vector<uint8_t>& v, const char* key, uint16_t vlen, uint16_t type) {
    Pad(v);
    const size_t s = v.size();
    P16(v, 0); P16(v, vlen); P16(v, type);
    for (const char* k = key; *k; ++k) P16(v, static_cast<uint8_t>(*k));
    P16(v, 0);
    Pad(v);
    return s;
}
void Close(std::vector<uint8_t>& v, size_t s) { const uint16_t n = static_cast<uint16_t>(v.size() - s); v[s] = n & 0xFF; v[s + 1] = n >> 8; }

// A hand-built VS_VERSIONINFO: file version 1.2.3.4, translation 0409/04B0, FileVersion "1.2.3.4", CompanyName "Acme".
std::vector<uint8_t> MakeBlock() {
    std::vector<uint8_t> v;
    const size_t root = Open(v, "VS_VERSION_INFO", 52, 0);
    P32(v, 0xFEEF04BD); P32(v, 0x10000); P32(v, 0x00010002); P32(v, 0x00030004); P32(v, 0x00010002); P32(v, 0x00030004);
    P32(v, 0x3F); P32(v, 0); P32(v, 0x40004); P32(v, 1); P32(v, 0); P32(v, 0); P32(v, 0);
    const size_t sfi = Open(v, "StringFileInfo", 0, 1);
    const size_t tbl = Open(v, "040904B0", 0, 1);
    auto str = [&](const char* k, const char* val) {
        const size_t s = Open(v, k, static_cast<uint16_t>(std::strlen(val) + 1), 1);
        for (const char* c = val; *c; ++c) P16(v, static_cast<uint8_t>(*c));
        P16(v, 0);
        Close(v, s);
    };
    str("CompanyName", "Acme");
    str("FileVersion", "1.2.3.4");
    Close(v, tbl); Close(v, sfi);
    const size_t vfi = Open(v, "VarFileInfo", 0, 1);
    const size_t tr = Open(v, "Translation", 4, 0);
    P32(v, 0x04B00409);
    Close(v, tr); Close(v, vfi);
    Close(v, root);
    return v;
}

// Minimal PE32+ with one .rsrc section; `block` empty = no resource directory.
void WritePe(const fs::path& p, const std::vector<uint8_t>& block) {
    std::vector<uint8_t> f(0x200, 0);
    auto w16 = [&](size_t o, uint16_t x) { std::memcpy(&f[o], &x, 2); };
    auto w32 = [&](size_t o, uint32_t x) { std::memcpy(&f[o], &x, 4); };
    f[0] = 'M'; f[1] = 'Z'; w32(0x3C, 0x40);
    std::memcpy(&f[0x40], "PE\0\0", 4);
    w16(0x44, 0x8664); w16(0x46, 1); w16(0x54, 0xF0); w16(0x56, 0x22);
    w16(0x58, 0x20B);
    std::vector<uint8_t> rs;
    if (!block.empty()) {
        auto dir = [&](uint32_t id, uint32_t off) { for (int i = 0; i < 12; ++i) rs.push_back(0); P16(rs, 0); P16(rs, 1); P32(rs, id); P32(rs, off); };
        dir(16, 0x80000018); dir(1, 0x80000030); dir(0x409, 0x48);
        P32(rs, 0x1058); P32(rs, static_cast<uint32_t>(block.size())); P32(rs, 0); P32(rs, 0);
        rs.insert(rs.end(), block.begin(), block.end());
        w32(0x58 + 0x70 + 16, 0x1000); w32(0x58 + 0x70 + 20, static_cast<uint32_t>(rs.size()));
    }
    const size_t sh = 0x58 + 0xF0;
    std::memcpy(&f[sh], ".rsrc", 5);
    w32(sh + 8, 0x1000); w32(sh + 12, 0x1000); w32(sh + 16, static_cast<uint32_t>(rs.size())); w32(sh + 20, 0x200);
    f.insert(f.end(), rs.begin(), rs.end());
    std::ofstream o(p, std::ios::binary);
    o.write(reinterpret_cast<const char*>(f.data()), static_cast<std::streamsize>(f.size()));
}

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
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    std::string WStr(uint64_t va) {
        std::string s;
        for (;; va += 2) { uint16_t c = 0; ex.ReadMem(va, &c, 2); if (!c) return s; s.push_back(static_cast<char>(c)); }
    }
    // Size (W) of `path`.
    uint32_t SizeW(const std::string& path) { PutW(kName, path); return static_cast<uint32_t>(Call("version.dll", "GetFileVersionInfoSizeW", {kName, kHandle})); }
    bool InfoW(const std::string& path, uint32_t n) {
        PutW(kName, path);
        return (Call("version.dll", "GetFileVersionInfoW", {kName, 0, n, kBuf}) & 0xFFFFFFFF) != 0;
    }
    // VerQueryValueW over the block at kBuf; fills the value VA / length.
    bool QW(const std::string& sub, uint64_t* va = nullptr, uint32_t* len = nullptr) {
        PutW(kSub, sub);
        const bool ok = (Call("version.dll", "VerQueryValueW", {kBuf, kSub, kOutPtr, kOutLen}) & 0xFFFFFFFF) != 0;
        if (va) *va = R64(kOutPtr);
        if (len) *len = R32(kOutLen);
        return ok;
    }
};

} // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / ("macky_x64_version_" + std::to_string(::getpid()));
    fs::create_directories(root);
    const std::vector<uint8_t> block = MakeBlock();
    WritePe(root / "app.exe", block);
    WritePe(root / "plain.exe", {});
    { std::ofstream f(root / "notes.txt"); f << "hello"; }

    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.path_map.emplace_back("C:\\Game", root.string());
    Guest g(cfg);

    // ---- pure core -------------------------------------------------------------------------------------------
    {
        std::vector<uint8_t> out;
        assert(macky::verinfo::ReadPeVersionResource((root / "app.exe").string(), out) == macky::verinfo::LoadStatus::Ok && out == block);
        assert(macky::verinfo::ReadPeVersionResource((root / "plain.exe").string(), out) == macky::verinfo::LoadStatus::NoVersionResource);
        assert(macky::verinfo::ReadPeVersionResource((root / "notes.txt").string(), out) == macky::verinfo::LoadStatus::NotPe);
        const auto syn = macky::verinfo::BuildSyntheticBlock("ntdll.dll");
        macky::verinfo::QueryResult q;
        assert(macky::verinfo::QueryBlock(syn.data(), syn.size(), u"\\", q) && q.length == 52);
        assert(macky::verinfo::IsSyntheticSystemFile("KERNEL32.DLL") && macky::verinfo::IsSyntheticSystemFile("c:\\windows\\system32\\user32.dll"));
        assert(!macky::verinfo::IsSyntheticSystemFile("C:\\Game\\kernel32.dll") && !macky::verinfo::IsSyntheticSystemFile("foo.dll"));
    }

    // ---- real PE through the guest path map ----------------------------------------------------------------------
    g.ex.WriteU32(kHandle, 0xDEAD);
    const uint32_t size = g.SizeW("C:\\Game\\app.exe");
    assert(size == block.size() && g.R32(kHandle) == 0 && g.Err() == 0);
    assert(g.SizeW("C:\\Game\\APP.EXE") == size); // case-insensitive path
    assert((g.Call("version.dll", "GetFileVersionInfoSizeW", {kName, 0}) & 0xFFFFFFFF) == size); // handle is optional
    assert(g.InfoW("C:\\Game\\app.exe", size));
    uint64_t va = 0; uint32_t len = 0;
    assert(g.QW("\\", &va, &len) && len == 52 && va == kBuf + 0x28 && g.R32(va) == 0xFEEF04BD);
    assert(g.R32(va + 8) == 0x00010002 && g.R32(va + 12) == 0x00030004);
    assert(g.QW("", &va, &len) && len == 52);
    assert(g.QW("\\VarFileInfo\\Translation", &va, &len) && len == 4 && g.R32(va) == 0x04B00409);
    assert(g.QW("\\StringFileInfo\\040904B0\\FileVersion", &va, &len) && len == 8 && g.WStr(va) == "1.2.3.4");
    assert(g.QW("\\stringfileinfo\\040904b0\\COMPANYNAME", &va, &len) && len == 5 && g.WStr(va) == "Acme"); // case-insensitive
    assert(!g.QW("\\StringFileInfo\\040904B0\\Nope", &va, &len) && va == 0 && len == 0 && g.Err() == 1813);
    assert(!g.QW("\\StringFileInfo\\0c0a04B0\\FileVersion") && g.Err() == 1813);
    // NULL pointers
    assert((g.Call("version.dll", "VerQueryValueW", {0, kSub, kOutPtr, kOutLen}) & 0xFFFFFFFF) == 0 && g.Err() == 87);

    // A variants and the Ex ones
    g.PutA(kName, "C:\\Game\\app.exe");
    assert((g.Call("version.dll", "GetFileVersionInfoSizeA", {kName, kHandle}) & 0xFFFFFFFF) == size);
    assert((g.Call("version.dll", "GetFileVersionInfoSizeExA", {0, kName, kHandle}) & 0xFFFFFFFF) == size);
    g.PutW(kName, "C:\\Game\\app.exe");
    assert((g.Call("version.dll", "GetFileVersionInfoSizeExW", {1, kName, kHandle}) & 0xFFFFFFFF) == size);
    g.ex.WriteMem(kBuf, std::vector<uint8_t>(size, 0).data(), size);
    g.PutA(kName, "C:\\Game\\app.exe");
    assert(g.Call("version.dll", "GetFileVersionInfoA", {kName, 0, size, kBuf}) & 1);
    g.PutA(kSub, "\\StringFileInfo\\040904B0\\FileVersion");
    assert(g.Call("version.dll", "VerQueryValueA", {kBuf, kSub, kOutPtr, kOutLen}) & 1);
    assert(g.R32(kOutLen) == 8 && g.ex.ReadCString(g.R64(kOutPtr)) == "1.2.3.4");
    g.PutA(kSub, "\\VarFileInfo\\Translation");
    assert(g.Call("version.dll", "VerQueryValueA", {kBuf, kSub, kOutPtr, kOutLen}) & 1);
    assert(g.R32(kOutLen) == 4 && g.R32(g.R64(kOutPtr)) == 0x04B00409);
    g.ex.WriteMem(kBuf, std::vector<uint8_t>(size, 0).data(), size);
    g.PutW(kName, "C:\\Game\\app.exe");
    assert(g.Call("version.dll", "GetFileVersionInfoExW", {0, kName, 0, size, kBuf}) & 1);
    assert(g.QW("\\StringFileInfo\\040904B0\\CompanyName", &va, &len) && g.WStr(va) == "Acme");
    // a short buffer gets the first bytes only
    g.ex.WriteMem(kBuf, std::vector<uint8_t>(16, 0xAA).data(), 16);
    assert(g.InfoW("C:\\Game\\app.exe", 8) && g.R32(kBuf) == (block[0] | block[1] << 8 | block[2] << 16 | block[3] << 24) && g.R32(kBuf + 8) == 0xAAAAAAAA);
    // NULL file / NULL buffer
    assert((g.Call("version.dll", "GetFileVersionInfoSizeW", {0, 0}) & 0xFFFFFFFF) == 0 && g.Err() == 87);
    assert((g.Call("version.dll", "GetFileVersionInfoW", {kName, 0, size, 0}) & 0xFFFFFFFF) == 0 && g.Err() == 87);

    // ---- errors ---------------------------------------------------------------------------------------------------
    assert(g.SizeW("C:\\Game\\missing.exe") == 0 && g.Err() == 2);
    assert(g.SizeW("C:\\Game\\plain.exe") == 0 && g.Err() == 1813);
    assert(g.SizeW("C:\\Game\\notes.txt") == 0 && g.Err() == 193);
    assert(!g.InfoW("C:\\Game\\missing.exe", 64) && g.Err() == 2);

    // ---- synthetic system DLLs ------------------------------------------------------------------------------------
    for (const char* p : {"ntdll.dll", "C:\\Windows\\System32\\kernel32.dll", "kernelbase.dll", "USER32.DLL"}) {
        const uint32_t n = g.SizeW(p);
        assert(n > 52 && g.Err() == 0 && n < 0x1000);
        assert(g.InfoW(p, n));
        assert(g.QW("\\", &va, &len) && len == 52 && g.R32(va) == 0xFEEF04BD);
        assert(g.R32(va + 8) == 0x000A0000 && (g.R32(va + 12) >> 16) == 19045 && g.R32(va + 16) == g.R32(va + 8));
        assert(g.QW("\\VarFileInfo\\Translation", &va, &len) && len == 4 && g.R32(va) == 0x04B00409);
        assert(g.QW("\\StringFileInfo\\040904b0\\FileVersion", &va, &len) && g.WStr(va).rfind("10.0.19045.", 0) == 0);
        assert(g.QW("\\StringFileInfo\\040904b0\\ProductVersion", &va, &len) && g.WStr(va).rfind("10.0.19045.", 0) == 0);
        assert(g.QW("\\StringFileInfo\\040904b0\\CompanyName", &va, &len) && g.WStr(va) == "Microsoft Corporation");
    }
    assert(g.SizeW("kernel32.dll") > 0 && g.InfoW("kernel32.dll", 4096));
    assert(g.QW("\\StringFileInfo\\040904b0\\OriginalFilename", &va, &len) && g.WStr(va) == "kernel32.dll");
    assert(g.SizeW("C:\\Windows\\System32\\nonexistent.dll") == 0 && g.Err() == 3);

    fs::remove_all(root);
    std::puts("[x64_version] GetFileVersionInfo / VerQueryValue: real PE, synthetic system DLLs, A/W/Ex, errors OK");
    return 0;
}
