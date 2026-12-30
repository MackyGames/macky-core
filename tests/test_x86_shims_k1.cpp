// Lot K1 + L2 of the KERNEL32 shims, run from guest x86 code (a tiny PE32 built here, no game file):
//  K1: FlsAlloc/FlsFree/FlsGetValue/FlsSetValue per thread (values, callbacks at thread exit by return and by
//      ExitThread, callbacks of FlsFree), TlsAlloc/TlsFree/TlsGetValue/TlsSetValue per thread, GetFileType,
//      FlushFileBuffers (data reaches the file), ExitProcess (code, from the main thread and from a worker).
//  L2: FileTimeToSystemTime, SystemTimeToFileTime (validation), FileTimeToLocalFileTime and
//      LocalFileTimeToFileTime (real zone), GetTimeZoneInformation (Bias, names, daylight rules for a northern
//      and a southern zone), GetProcessTimes, SetFileTime / GetFileTime / GetFileInformationByHandle on a real file.
#include "macky/pe_loader.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_hybrid.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// ---- PE32 with a 4 KB .text (0x401000), a 4 KB .data (0x402000) and KERNEL32 imports ----------------
constexpr uint32_t kText = 0x00401000u;
constexpr uint32_t kData = 0x00402000u;
constexpr uint32_t kIat = 0x00403300u; // IAT slot of import i = kIat + 4 * i

void W16(std::vector<uint8_t>& b, size_t off, uint16_t v) { std::memcpy(b.data() + off, &v, 2); }
void W32(std::vector<uint8_t>& b, size_t off, uint32_t v) { std::memcpy(b.data() + off, &v, 4); }

struct Arg { enum Kind { kImm, kMem, kEax } kind; uint32_t v; };
Arg I(uint32_t v) { return {Arg::kImm, v}; }
Arg M(uint32_t addr) { return {Arg::kMem, addr}; } // push dword [addr]
Arg EAX() { return {Arg::kEax, 0}; }

struct Program {
    std::vector<uint8_t> text = std::vector<uint8_t>(0x1000, 0xCC);
    std::vector<std::string> imports;

    uint32_t Slot(const std::string& name) {
        for (size_t i = 0; i < imports.size(); ++i)
            if (imports[i] == name) return kIat + 4u * static_cast<uint32_t>(i);
        imports.push_back(name);
        return kIat + 4u * static_cast<uint32_t>(imports.size() - 1);
    }

    // Emitter positioned at a VA inside .text.
    struct Emit {
        Program& p;
        uint32_t at;
        void Byte(std::initializer_list<uint8_t> bytes) { for (uint8_t b : bytes) p.text[at++ - kText] = b; }
        void Dword(uint32_t v) { std::memcpy(&p.text[at - kText], &v, 4); at += 4; }
        // stdcall import call: pushes the arguments right to left.
        Emit& Call(const std::string& name, std::vector<Arg> args = {}) {
            for (auto it = args.rbegin(); it != args.rend(); ++it) {
                switch (it->kind) {
                    case Arg::kImm: Byte({0x68}); Dword(it->v); break;
                    case Arg::kMem: Byte({0xFF, 0x35}); Dword(it->v); break;
                    case Arg::kEax: Byte({0x50}); break;
                }
            }
            Byte({0xFF, 0x15}); Dword(p.Slot(name));
            return *this;
        }
        Emit& Store(uint32_t addr) { Byte({0xA3}); Dword(addr); return *this; }      // mov [addr], eax
        Emit& Load(uint32_t addr) { Byte({0xA1}); Dword(addr); return *this; }       // mov eax, [addr]
        Emit& Inc(uint32_t addr) { Byte({0xFF, 0x05}); Dword(addr); return *this; }  // inc dword [addr]
        Emit& Xor() { Byte({0x33, 0xC0}); return *this; }                           // xor eax, eax
        Emit& Ret(uint16_t n = 0) {
            if (n == 0) Byte({0xC3}); else { Byte({0xC2}); Byte({static_cast<uint8_t>(n & 0xFF), static_cast<uint8_t>(n >> 8)}); }
            return *this;
        }
        // GetLastError into [addr].
        Emit& StoreLastError(uint32_t addr) { return Call("GetLastError").Store(addr); }
    };
    Emit At(uint32_t va) { return Emit{*this, va}; }

    std::vector<uint8_t> Build() {
        std::vector<uint8_t> pe(0x2C00, 0);
        W16(pe, 0x00, 0x5A4Du);
        W32(pe, 0x3C, 0x80u);
        W32(pe, 0x80, 0x00004550u);
        W16(pe, 0x84, 0x014Cu);
        W16(pe, 0x86, 3u);
        W16(pe, 0x94, 0xE0u);
        W16(pe, 0x98, 0x010Bu);
        W32(pe, 0x98 + 16, 0x1000u);     // entry point
        W32(pe, 0x98 + 28, 0x00400000u); // image base
        W32(pe, 0x98 + 56, 0x4000u);     // size of image
        W32(pe, 0x98 + 92, 16u);
        W32(pe, 0x98 + 104, 0x3000u);    // import directory
        W32(pe, 0x98 + 108, 40u);
        auto section = [&](size_t idx, const char* name, uint32_t va, uint32_t raw, uint32_t size, uint32_t flags) {
            const size_t off = 0x178 + idx * 40;
            std::memcpy(pe.data() + off, name, std::strlen(name));
            W32(pe, off + 8, size);
            W32(pe, off + 12, va);
            W32(pe, off + 16, size);
            W32(pe, off + 20, raw);
            W32(pe, off + 36, flags);
        };
        section(0, ".text", 0x1000, 0x400, 0x1000, 0x60000020u);
        section(1, ".data", 0x2000, 0x1400, 0x1000, 0xC0000040u);
        section(2, ".idata", 0x3000, 0x2400, 0x800, 0xC0000040u);
        std::memcpy(pe.data() + 0x400, text.data(), text.size());
        const size_t idata = 0x2400;
        W32(pe, idata + 0, 0x3100u);  // OriginalFirstThunk
        W32(pe, idata + 12, 0x3500u); // name
        W32(pe, idata + 16, 0x3300u); // FirstThunk
        std::memcpy(pe.data() + idata + 0x500, "KERNEL32.dll", 13);
        uint32_t hint = 0x3600u;
        for (size_t i = 0; i < imports.size(); ++i) {
            W32(pe, idata + 0x100 + i * 4, hint);
            W32(pe, idata + 0x300 + i * 4, hint);
            std::memcpy(pe.data() + idata + (hint - 0x3000u) + 2, imports[i].c_str(), imports[i].size() + 1);
            hint += static_cast<uint32_t>((2 + imports[i].size() + 1 + 1) & ~size_t{1});
        }
        return pe;
    }
};

struct Run {
    macky::X86HybridExecutor exec;
    macky::HybridRunResult res;
    uint32_t U32(uint32_t addr) {
        uint32_t v = 0xDEADBEEFu;
        const bool ok = exec.ReadGuestU32(addr, v);
        assert(ok);
        return v;
    }
    uint64_t U64(uint32_t addr) { return static_cast<uint64_t>(U32(addr)) | (static_cast<uint64_t>(U32(addr + 4)) << 32); }
};

// Loads `prog`, lets the caller seed guest memory, runs it and returns the executor for inspection.
template <typename Seed>
std::unique_ptr<Run> Execute(Program& prog, Seed seed, uint64_t max_steps = 30000000ull) {
    auto bytes = prog.Build();
    macky::PeImage pe;
    const bool loaded = pe.LoadFromBytes(bytes);
    assert(loaded);
    auto run = std::make_unique<Run>();
    const bool ok = run->exec.LoadPe(pe);
    assert(ok);
    seed(run->exec);
    run->res = run->exec.RunFromEntry(max_steps);
    if (!run->res.halted_cleanly)
        std::cerr << "[test_x86_shims_k1] run did not halt: " << run->res.error << " (steps " << run->res.steps_executed << ")\n";
    return run;
}
void NoSeed(macky::X86HybridExecutor&) {}

constexpr uint32_t kInfinite = 0xFFFFFFFFu;

// CreateThread(0, 0, start, 0, 0, 0) -> handle in eax.
void CreateWorker(Program::Emit& e, uint32_t start) {
    e.Call("CreateThread", {I(0), I(0), I(start), I(0), I(0), I(0)});
}

// ---- K1: FLS ------------------------------------------------------------------------------------------
void TestFlsPerThreadAndCallbacks() {
    Program p;
    constexpr uint32_t kCallback = kText + 0x300, kWorker1 = kText + 0x400, kWorker2 = kText + 0x500;
    auto m = p.At(kText);
    m.Call("FlsAlloc", {I(kCallback)}).Store(kData + 0x00);                      // index
    m.Call("FlsSetValue", {M(kData + 0x00), I(0xAAAA)}).Store(kData + 0x04);      // main's value
    CreateWorker(m, kWorker1);
    m.Store(kData + 0x08);
    m.Call("WaitForSingleObject", {M(kData + 0x08), I(kInfinite)});
    m.Call("FlsGetValue", {M(kData + 0x00)}).Store(kData + 0x0C);                 // main's value survived the worker
    m.Load(kData + 0x34).Store(kData + 0x40).Load(kData + 0x30).Store(kData + 0x44); // callbacks so far: count, last arg
    CreateWorker(m, kWorker2);
    m.Store(kData + 0x10);
    m.Call("WaitForSingleObject", {M(kData + 0x10), I(kInfinite)});
    m.Call("GetExitCodeThread", {M(kData + 0x10), I(kData + 0x14)});
    m.Load(kData + 0x34).Store(kData + 0x48).Load(kData + 0x30).Store(kData + 0x4C);
    m.Call("FlsFree", {M(kData + 0x00)}).Store(kData + 0x18);                      // calls the callback with main's value
    m.Load(kData + 0x34).Store(kData + 0x50).Load(kData + 0x30).Store(kData + 0x54);
    m.Call("FlsGetValue", {M(kData + 0x00)}).Store(kData + 0x1C).StoreLastError(kData + 0x20); // freed index
    m.Call("FlsSetValue", {M(kData + 0x00), I(1)}).Store(kData + 0x24).StoreLastError(kData + 0x28);
    m.Call("FlsFree", {I(0x7F)}).Store(kData + 0x58).StoreLastError(kData + 0x5C); // never allocated
    m.Call("FlsGetValue", {I(0x80)}).Store(kData + 0x60).StoreLastError(kData + 0x64); // beyond FLS_MAXIMUM_AVAILABLE
    m.Xor().Ret();

    // Callback(PVOID data): remembers the data and counts.
    auto cb = p.At(kCallback);
    cb.Byte({0x8B, 0x44, 0x24, 0x04}); // mov eax, [esp+4]
    cb.Store(kData + 0x30).Inc(kData + 0x34).Ret(4);

    // Worker 1 returns from its start routine: sees no value of its own, stores one, reads it back.
    auto w1 = p.At(kWorker1);
    w1.Call("FlsGetValue", {M(kData + 0x00)}).Store(kData + 0x70);
    w1.Call("FlsSetValue", {M(kData + 0x00), I(0x1234)}).Store(kData + 0x74);
    w1.Call("FlsGetValue", {M(kData + 0x00)}).Store(kData + 0x78);
    w1.Xor().Ret(4);

    // Worker 2 leaves through ExitThread(9) with a value stored.
    auto w2 = p.At(kWorker2);
    w2.Call("FlsSetValue", {M(kData + 0x00), I(0x5678)});
    w2.Call("ExitThread", {I(9)});

    auto run = Execute(p, NoSeed);
    assert(run->res.halted_cleanly);
    assert(run->U32(kData + 0x00) == 0u);   // first index
    assert(run->U32(kData + 0x04) == 1u);   // FlsSetValue ok
    assert(run->U32(kData + 0x70) == 0u);   // the worker does not see main's 0xAAAA
    assert(run->U32(kData + 0x74) == 1u);
    assert(run->U32(kData + 0x78) == 0x1234u);
    assert(run->U32(kData + 0x0C) == 0xAAAAu); // main's value untouched by the worker
    assert(run->U32(kData + 0x40) == 1u && run->U32(kData + 0x44) == 0x1234u); // worker 1's exit ran the callback once
    assert(run->U32(kData + 0x14) == 9u);   // ExitThread's code survived the callback
    assert(run->U32(kData + 0x48) == 2u && run->U32(kData + 0x4C) == 0x5678u); // ... and worker 2's
    assert(run->U32(kData + 0x18) == 1u);   // FlsFree ok
    assert(run->U32(kData + 0x50) == 3u && run->U32(kData + 0x54) == 0xAAAAu); // FlsFree called it for main's value
    assert(run->U32(kData + 0x1C) == 0u && run->U32(kData + 0x20) == 87u);     // freed index: ERROR_INVALID_PARAMETER
    assert(run->U32(kData + 0x24) == 0u && run->U32(kData + 0x28) == 87u);
    assert(run->U32(kData + 0x58) == 0u && run->U32(kData + 0x5C) == 87u);
    assert(run->U32(kData + 0x60) == 0u && run->U32(kData + 0x64) == 87u);
    std::cout << "[test_x86_shims_k1] Fls per thread, callbacks at thread exit and FlsFree OK.\n";
}

void TestFlsSuccessClearsLastError() {
    Program p;
    auto m = p.At(kText);
    m.Call("FlsAlloc", {I(0)}).Store(kData);
    m.Call("SetLastError", {I(1234)});
    m.Call("FlsSetValue", {M(kData), I(7)});
    m.StoreLastError(kData + 4);
    m.Call("SetLastError", {I(1234)});
    m.Call("FlsGetValue", {M(kData)}).Store(kData + 8);
    m.StoreLastError(kData + 12);
    m.Xor().Ret();
    auto run = Execute(p, NoSeed);
    assert(run->res.halted_cleanly);
    assert(run->U32(kData + 4) == 0u);
    assert(run->U32(kData + 8) == 7u && run->U32(kData + 12) == 0u);
    std::cout << "[test_x86_shims_k1] FlsSetValue/FlsGetValue clear the last error on success OK.\n";
}

// ---- K1: TLS -----------------------------------------------------------------------------------------
void TestTlsPerThreadAndReuse() {
    Program p;
    constexpr uint32_t kWorker = kText + 0x400;
    auto m = p.At(kText);
    m.Call("TlsAlloc").Store(kData + 0x00);
    m.Call("TlsSetValue", {M(kData + 0x00), I(0x77)});
    CreateWorker(m, kWorker);
    m.Store(kData + 0x04);
    m.Call("WaitForSingleObject", {M(kData + 0x04), I(kInfinite)});
    m.Call("TlsGetValue", {M(kData + 0x00)}).Store(kData + 0x08);
    m.Call("TlsFree", {M(kData + 0x00)}).Store(kData + 0x0C);
    m.Call("TlsAlloc").Store(kData + 0x10);                                  // the freed index comes back...
    m.Call("TlsGetValue", {M(kData + 0x10)}).Store(kData + 0x14);            // ... zeroed
    m.Call("TlsFree", {I(63)}).Store(kData + 0x18).StoreLastError(kData + 0x1C); // not allocated
    m.Call("TlsGetValue", {I(64)}).Store(kData + 0x20).StoreLastError(kData + 0x24);
    m.Call("TlsSetValue", {I(64), I(1)}).Store(kData + 0x28).StoreLastError(kData + 0x2C);
    m.Xor().Ret();
    auto w = p.At(kWorker);
    w.Call("TlsGetValue", {M(kData + 0x00)}).Store(kData + 0x30);
    w.Call("TlsSetValue", {M(kData + 0x00), I(9)});
    w.Xor().Ret(4);

    auto run = Execute(p, NoSeed);
    assert(run->res.halted_cleanly);
    assert(run->U32(kData + 0x30) == 0u);  // the worker starts with its own empty slot
    assert(run->U32(kData + 0x08) == 0x77u);
    assert(run->U32(kData + 0x0C) == 1u);
    assert(run->U32(kData + 0x10) == run->U32(kData + 0x00)); // lowest free index is reused
    assert(run->U32(kData + 0x14) == 0u);
    assert(run->U32(kData + 0x18) == 0u && run->U32(kData + 0x1C) == 87u);
    assert(run->U32(kData + 0x20) == 0u && run->U32(kData + 0x24) == 87u);
    assert(run->U32(kData + 0x28) == 0u && run->U32(kData + 0x2C) == 87u);
    std::cout << "[test_x86_shims_k1] Tls per thread, TlsFree reuse and invalid indexes OK.\n";
}

// ---- K1: ExitProcess ---------------------------------------------------------------------------------
void TestExitProcess() {
    {
        Program p;
        auto m = p.At(kText);
        m.Call("ExitProcess", {I(0x2A)});
        m.Call("SetLastError", {I(1)}); // never reached
        m.Xor().Ret();
        auto run = Execute(p, NoSeed);
        assert(run->res.halted_cleanly && run->res.exit_eax == 0x2Au);
    }
    {
        // A worker calls ExitProcess(0x33) while main waits forever: the whole run ends with that code.
        Program p;
        constexpr uint32_t kWorker = kText + 0x400;
        auto m = p.At(kText);
        CreateWorker(m, kWorker);
        m.Store(kData);
        m.Call("WaitForSingleObject", {M(kData), I(kInfinite)});
        m.Call("SetLastError", {I(1)});
        m.Xor().Ret();
        auto w = p.At(kWorker);
        w.Call("ExitProcess", {I(0x33)});
        w.Xor().Ret(4);
        auto run = Execute(p, NoSeed);
        assert(run->res.halted_cleanly && run->res.exit_eax == 0x33u);
    }
    std::cout << "[test_x86_shims_k1] ExitProcess code from the main thread and from a worker OK.\n";
}

// ---- K1 + L2: files ----------------------------------------------------------------------------------
uint64_t FileTimeOf(int y, int mo, int d, int h, int mi, int s) {
    tm t{};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_hour = h; t.tm_min = mi; t.tm_sec = s;
    return (static_cast<uint64_t>(timegm(&t)) + 11644473600ull) * 10000000ull;
}

void TestFileTypeFlushAndTimes() {
    const fs::path root = fs::temp_directory_path() / ("macky_k1_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    macky::Win32Vfs::Instance().SetGameRoot(root.string());

    Program p;
    constexpr uint32_t kPath = kData + 0x100, kPayload = kData + 0x140, kInfo1 = kData + 0x200, kInfo2 = kData + 0x240,
                       kTimes = kData + 0x300;
    auto m = p.At(kText);
    m.Call("CreateFileA", {I(kPath), I(0xC0000000u), I(0), I(0), I(2), I(0x80), I(0)}).Store(kData + 0x00); // read+write, CREATE_ALWAYS
    m.Call("GetFileType", {M(kData + 0x00)}).Store(kData + 0x04).StoreLastError(kData + 0x08);
    m.Call("WriteFile", {M(kData + 0x00), I(kPayload), I(5), I(kData + 0x0C), I(0)});
    m.Call("CreateFileA", {I(kPath), I(0x80000000u), I(3), I(0), I(3), I(0x80), I(0)}).Store(kData + 0x10); // read-only, OPEN_EXISTING
    m.Call("GetFileSize", {M(kData + 0x10), I(0)}).Store(kData + 0x14);               // 0 while the data sits in stdio
    m.Call("FlushFileBuffers", {M(kData + 0x00)}).Store(kData + 0x18);
    m.Call("CreateFileA", {I(kPath), I(0x80000000u), I(3), I(0), I(3), I(0x80), I(0)}).Store(kData + 0x1C);
    m.Call("GetFileSize", {M(kData + 0x1C), I(0)}).Store(kData + 0x20);               // 5 after the flush
    m.Call("FlushFileBuffers", {M(kData + 0x10)}).Store(kData + 0x24).StoreLastError(kData + 0x28); // read-only handle
    m.Call("FlushFileBuffers", {I(0xFFFFFFFFu)}).Store(kData + 0x2C).StoreLastError(kData + 0x30);
    m.Call("GetFileInformationByHandle", {M(kData + 0x00), I(kInfo1)}).Store(kData + 0x34);
    m.Call("SetFileTime", {M(kData + 0x00), I(kTimes), I(kTimes + 8), I(kTimes + 16)}).Store(kData + 0x38);
    m.Call("GetFileInformationByHandle", {M(kData + 0x00), I(kInfo2)}).Store(kData + 0x3C);
    m.Call("SetFileTime", {M(kData + 0x10), I(kTimes), I(0), I(0)}).Store(kData + 0x40).StoreLastError(kData + 0x44); // read-only
    m.Call("GetFileTime", {M(kData + 0x00), I(kData + 0x380), I(0), I(kData + 0x388)}).Store(kData + 0x48);
    m.Call("GetFileType", {I(0xFFFFFFFFu)}).Store(kData + 0x4C).StoreLastError(kData + 0x50);
    m.Call("GetStdHandle", {I(0xFFFFFFF5u)});                                       // STD_OUTPUT_HANDLE
    m.Call("GetFileType", {EAX()}).Store(kData + 0x54);
    m.Call("CreateEventA", {I(0), I(0), I(0), I(0)}).Store(kData + 0x58);
    m.Call("GetFileType", {M(kData + 0x58)}).Store(kData + 0x5C).StoreLastError(kData + 0x60);
    m.Call("CreateNamedPipeA", {I(0), I(0), I(0), I(0), I(0), I(0), I(0), I(0)}).Store(kData + 0x64);
    m.Call("GetFileType", {M(kData + 0x64)}).Store(kData + 0x68);
    m.Call("GetFileInformationByHandle", {I(0xFFFFFFFFu), I(kInfo1 + 0x80)}).Store(kData + 0x6C).StoreLastError(kData + 0x70);
    m.Call("CloseHandle", {M(kData + 0x10)});
    m.Call("CloseHandle", {M(kData + 0x1C)});
    m.Call("CloseHandle", {M(kData + 0x00)});
    m.Xor().Ret();

    const uint64_t ct = FileTimeOf(2001, 2, 3, 4, 5, 6), at = FileTimeOf(2002, 3, 4, 5, 6, 7), wt = FileTimeOf(2003, 4, 5, 6, 7, 8);
    const time_t before = std::time(nullptr);
    auto run = Execute(p, [&](macky::X86HybridExecutor& e) {
        const char path[] = "C:\\k1file.bin";
        e.WriteGuestBytes(kPath, path, sizeof(path));
        e.WriteGuestBytes(kPayload, "hello", 5);
        const uint64_t t[3] = {ct, at, wt};
        e.WriteGuestBytes(kTimes, t, sizeof(t));
    });
    const time_t after = std::time(nullptr);
    assert(run->res.halted_cleanly);
    assert(run->U32(kData + 0x00) != 0xFFFFFFFFu);
    assert(run->U32(kData + 0x04) == 1u && run->U32(kData + 0x08) == 0u); // FILE_TYPE_DISK
    assert(run->U32(kData + 0x0C) == 5u);
    assert(run->U32(kData + 0x14) == 0u);   // not flushed yet: another handle sees an empty file
    assert(run->U32(kData + 0x18) == 1u);
    assert(run->U32(kData + 0x20) == 5u);   // FlushFileBuffers pushed the data to the file
    assert(run->U32(kData + 0x24) == 0u && run->U32(kData + 0x28) == 5u);   // ERROR_ACCESS_DENIED
    assert(run->U32(kData + 0x2C) == 0u && run->U32(kData + 0x30) == 6u);   // ERROR_INVALID_HANDLE
    // GetFileInformationByHandle before SetFileTime: real, recent dates and the real size.
    assert(run->U32(kData + 0x34) == 1u);
    assert(run->U32(kInfo1 + 0) == 0x20u);
    assert(run->U32(kInfo1 + 36) == 5u && run->U32(kInfo1 + 32) == 0u);
    assert(run->U32(kInfo1 + 40) == 1u);
    const uint64_t now_lo = FileTimeOf(1970, 1, 1, 0, 0, 0) + static_cast<uint64_t>(before - 2) * 10000000ull;
    const uint64_t now_hi = FileTimeOf(1970, 1, 1, 0, 0, 0) + static_cast<uint64_t>(after + 2) * 10000000ull;
    for (uint32_t off : {4u, 12u, 20u}) {
        const uint64_t v = run->U64(kInfo1 + off);
        assert(v >= now_lo && v <= now_hi);
    }
    // SetFileTime applied to the real file and read back both ways.
    assert(run->U32(kData + 0x38) == 1u && run->U32(kData + 0x3C) == 1u);
    assert(run->U64(kInfo2 + 4) == ct && run->U64(kInfo2 + 12) == at && run->U64(kInfo2 + 20) == wt);
    assert(run->U32(kData + 0x40) == 0u && run->U32(kData + 0x44) == 5u); // read-only handle: ERROR_ACCESS_DENIED
    assert(run->U32(kData + 0x48) == 1u);
    assert(run->U64(kData + 0x380) == ct && run->U64(kData + 0x388) == wt);
    struct stat st{};
    assert(::stat((root / "k1file.bin").c_str(), &st) == 0);
    assert(st.st_size == 5);
    assert(st.st_mtimespec.tv_sec == static_cast<time_t>(wt / 10000000ull - 11644473600ull));
    assert(st.st_atimespec.tv_sec == static_cast<time_t>(at / 10000000ull - 11644473600ull));
    std::ifstream in(root / "k1file.bin", std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(content == "hello");
    // GetFileType of the rest.
    assert(run->U32(kData + 0x4C) == 0u && run->U32(kData + 0x50) == 6u); // invalid handle: UNKNOWN + ERROR_INVALID_HANDLE
    assert(run->U32(kData + 0x54) == 2u);                                 // standard handle: CHAR
    assert(run->U32(kData + 0x5C) == 0u && run->U32(kData + 0x60) == 6u); // an event is not a file
    assert(run->U32(kData + 0x68) == 3u);                                 // named pipe: PIPE
    assert(run->U32(kData + 0x6C) == 0u && run->U32(kData + 0x70) == 6u);
    fs::remove_all(root);
    std::cout << "[test_x86_shims_k1] GetFileType, FlushFileBuffers, Get/SetFileTime and GetFileInformationByHandle OK.\n";
}

void TestFindFirstFileDates() {
    const fs::path root = fs::temp_directory_path() / ("macky_k1f_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    macky::Win32Vfs::Instance().SetGameRoot(root.string());
    {
        std::ofstream(root / "dated.txt") << "abc";
        timespec ts[2] = {{1000000000, 0}, {1100000000, 0}}; // atime 2001-09-09, mtime 2004-11-09
        const bool ok = ::utimensat(AT_FDCWD, (root / "dated.txt").c_str(), ts, 0) == 0;
        assert(ok);
    }
    Program p;
    constexpr uint32_t kPattern = kData + 0x100, kFindData = kData + 0x200;
    auto m = p.At(kText);
    m.Call("FindFirstFileA", {I(kPattern), I(kFindData)}).Store(kData);
    m.Call("GetFileAttributesExA", {I(kPattern + 0x40), I(0), I(kData + 0x400)}).Store(kData + 4);
    m.Xor().Ret();
    auto run = Execute(p, [&](macky::X86HybridExecutor& e) {
        const char pat[] = "C:\\dated.txt";
        e.WriteGuestBytes(kPattern, pat, sizeof(pat));
        e.WriteGuestBytes(kPattern + 0x40, pat, sizeof(pat));
    });
    assert(run->res.halted_cleanly && run->U32(kData) != 0xFFFFFFFFu);
    const uint64_t mt = (1100000000ull + 11644473600ull) * 10000000ull;
    const uint64_t at = (1000000000ull + 11644473600ull) * 10000000ull;
    assert(run->U64(kFindData + 20) == mt);
    assert(run->U64(kFindData + 12) == at); // last access is the real one, not a copy of the write time
    assert(run->U32(kData + 4) == 1u);
    assert(run->U64(kData + 0x400 + 20) == mt && run->U64(kData + 0x400 + 12) == at); // GetFileAttributesEx dates
    assert(run->U64(kData + 0x400 + 4) != 0u);
    fs::remove_all(root);
    std::cout << "[test_x86_shims_k1] FindFirstFile / GetFileAttributesEx real dates OK.\n";
}

// ---- L2: time conversions -----------------------------------------------------------------------------
void TestFileTimeSystemTime() {
    Program p;
    constexpr uint32_t kFt = kData + 0x100, kSt = kData + 0x200;
    auto m = p.At(kText);
    m.Call("FileTimeToSystemTime", {I(kFt + 0), I(kSt + 0x00)}).Store(kData + 0x00);     // 2004-02-29 23:59:58.123
    m.Call("FileTimeToSystemTime", {I(kFt + 8), I(kSt + 0x10)}).Store(kData + 0x04);     // 1601-01-01
    m.Call("FileTimeToSystemTime", {I(kFt + 16), I(kSt + 0x20)}).Store(kData + 0x08);    // 30827-12-14 (end of range)
    m.Call("FileTimeToSystemTime", {I(kFt + 24), I(kSt + 0x30)}).Store(kData + 0x0C).StoreLastError(kData + 0x10); // > INT64_MAX
    m.Call("SystemTimeToFileTime", {I(kSt + 0x00), I(kData + 0x300)}).Store(kData + 0x14); // round trip
    m.Call("SystemTimeToFileTime", {I(kSt + 0x40), I(kData + 0x308)}).Store(kData + 0x18).StoreLastError(kData + 0x1C); // month 13
    m.Call("SystemTimeToFileTime", {I(kSt + 0x50), I(kData + 0x310)}).Store(kData + 0x20).StoreLastError(kData + 0x24); // 2001-02-29
    m.Call("SystemTimeToFileTime", {I(kSt + 0x60), I(kData + 0x318)}).Store(kData + 0x28);                              // 2000-02-29
    m.Call("SystemTimeToFileTime", {I(kSt + 0x70), I(kData + 0x320)}).Store(kData + 0x2C).StoreLastError(kData + 0x30); // 24:00:00
    m.Call("SystemTimeToFileTime", {I(kSt + 0x80), I(kData + 0x328)}).Store(kData + 0x34);                              // wDayOfWeek ignored
    m.Xor().Ret();
    const uint64_t t1 = FileTimeOf(2004, 2, 29, 23, 59, 58) + 1230000ull; // .123 s
    auto run = Execute(p, [&](macky::X86HybridExecutor& e) {
        const uint64_t fts[4] = {t1, 0ull, FileTimeOf(30827, 12, 14, 2, 48, 5), 0x8000000000000000ull};
        e.WriteGuestBytes(kFt, fts, sizeof(fts));
        const uint16_t sts[9][8] = {
            {0, 0, 0, 0, 0, 0, 0, 0}, {}, {}, {},
            {2001, 13, 0, 1, 0, 0, 0, 0},   // 0x40: month 13
            {2001, 2, 0, 29, 0, 0, 0, 0},   // 0x50: not a leap year
            {2000, 2, 0, 29, 12, 30, 0, 0}, // 0x60: leap year
            {2001, 1, 0, 1, 24, 0, 0, 0},   // 0x70: hour 24
            {1999, 12, 6, 31, 23, 59, 59, 999}, // 0x80: wDayOfWeek wrong on purpose
        };
        for (int i = 4; i < 9; ++i) e.WriteGuestBytes(kSt + i * 16, sts[i], 16);
    });
    assert(run->res.halted_cleanly);
    auto st = [&](uint32_t off, int i) { uint16_t v = 0; run->exec.ReadGuestBytes(kSt + off + i * 2u, &v, 2); return v; };
    assert(run->U32(kData + 0x00) == 1u);
    assert(st(0x00, 0) == 2004 && st(0x00, 1) == 2 && st(0x00, 2) == 0 /* Sunday */ && st(0x00, 3) == 29 && st(0x00, 4) == 23 &&
           st(0x00, 5) == 59 && st(0x00, 6) == 58 && st(0x00, 7) == 123);
    assert(run->U32(kData + 0x04) == 1u);
    assert(st(0x10, 0) == 1601 && st(0x10, 1) == 1 && st(0x10, 2) == 1 /* Monday */ && st(0x10, 3) == 1 && st(0x10, 4) == 0);
    assert(run->U32(kData + 0x08) == 1u);
    assert(st(0x20, 0) == 30827 && st(0x20, 1) == 12 && st(0x20, 3) == 14 && st(0x20, 4) == 2 && st(0x20, 5) == 48 && st(0x20, 6) == 5);
    assert(run->U32(kData + 0x0C) == 0u && run->U32(kData + 0x10) == 87u);
    assert(run->U32(kData + 0x14) == 1u && run->U64(kData + 0x300) == t1);
    assert(run->U32(kData + 0x18) == 0u && run->U32(kData + 0x1C) == 87u);
    assert(run->U32(kData + 0x20) == 0u && run->U32(kData + 0x24) == 87u);
    assert(run->U32(kData + 0x28) == 1u && run->U64(kData + 0x318) == FileTimeOf(2000, 2, 29, 12, 30, 0));
    assert(run->U32(kData + 0x2C) == 0u && run->U32(kData + 0x30) == 87u);
    assert(run->U32(kData + 0x34) == 1u && run->U64(kData + 0x328) == FileTimeOf(1999, 12, 31, 23, 59, 59) + 9990000ull);
    std::cout << "[test_x86_shims_k1] FileTimeToSystemTime / SystemTimeToFileTime (range, leap years, errors) OK.\n";
}

void SetZone(const char* tz);

void TestTzSpecificLocalTime() {
    constexpr uint32_t kIn = kData + 0x100, kOut = kData + 0x200;
    Program p;
    auto m = p.At(kText);
    for (uint32_t i = 0; i < 2; ++i) {
        m.Call("SystemTimeToTzSpecificLocalTime", {I(0), I(kIn + i * 16), I(kOut + i * 32)}).Store(kData + i * 8);
        m.Call("TzSpecificLocalTimeToSystemTime", {I(0), I(kOut + i * 32), I(kOut + i * 32 + 16)}).Store(kData + i * 8 + 4);
    }
    m.Call("SystemTimeToTzSpecificLocalTime", {I(kIn), I(kIn), I(kOut)}).Store(kData + 0x20).StoreLastError(kData + 0x24);
    m.Xor().Ret();
    const uint16_t in[2][8] = {{2020, 6, 1, 1, 2, 30, 5, 7}, {2020, 1, 3, 1, 2, 30, 5, 7}}; // UTC
    SetZone("America/New_York");
    auto run = Execute(p, [&](macky::X86HybridExecutor& e) { e.WriteGuestBytes(kIn, in, sizeof(in)); });
    assert(run->res.halted_cleanly);
    auto st = [&](uint32_t va, int i) { uint16_t v = 0; run->exec.ReadGuestBytes(va + i * 2u, &v, 2); return static_cast<int>(v); };
    // The offset of the date converted, whatever today is: EDT in June, EST in January.
    assert(run->U32(kData) == 1u && st(kOut, 1) == 5 && st(kOut, 3) == 31 && st(kOut, 4) == 22 && st(kOut, 5) == 30 && st(kOut, 7) == 7);
    assert(run->U32(kData + 8) == 1u && st(kOut + 32, 0) == 2019 && st(kOut + 32, 3) == 31 && st(kOut + 32, 4) == 21);
    for (uint32_t i = 0; i < 2; ++i) {
        assert(run->U32(kData + i * 8 + 4) == 1u);
        for (int k = 0; k < 8; ++k) assert(st(kOut + i * 32 + 16, k) == in[i][k]);
    }
    assert(run->U32(kData + 0x20) == 0u && run->U32(kData + 0x24) == 87u); // an explicit zone is not supported
    SetZone("UTC");
    std::cout << "[test_x86_shims_k1] SystemTimeToTzSpecificLocalTime and back OK.\n";
}

struct TzCase { const char* tz; };

void SetZone(const char* tz) {
    setenv("TZ", tz, 1);
    tzset();
}

void TestLocalFileTimeAndZone() {
    constexpr uint32_t kFt = kData + 0x100, kTz = kData + 0x400;
    Program p;
    auto m = p.At(kText);
    m.Call("FileTimeToLocalFileTime", {I(kFt), I(kData + 0x200)}).Store(kData + 0x00);
    m.Call("LocalFileTimeToFileTime", {I(kData + 0x200), I(kData + 0x208)}).Store(kData + 0x04);
    m.Call("FileTimeToLocalFileTime", {I(kFt + 8), I(kData + 0x210)}).Store(kData + 0x08).StoreLastError(kData + 0x0C); // 1601: would go negative
    m.Call("GetTimeZoneInformation", {I(kTz)}).Store(kData + 0x10);
    m.Xor().Ret();
    const uint64_t ft = FileTimeOf(2020, 6, 1, 12, 0, 0);

    struct Expect { const char* tz; int bias; bool dst; const char* std_name; };
    for (const Expect& z : {Expect{"Asia/Kolkata", -330, false, "IST"}, Expect{"America/Bogota", 300, false, nullptr},
                            Expect{"America/New_York", 300, true, "EST"}, Expect{"Australia/Sydney", -600, true, nullptr}}) {
        SetZone(z.tz);
        auto run = Execute(p, [&](macky::X86HybridExecutor& e) {
            const uint64_t fts[2] = {ft, 0ull};
            e.WriteGuestBytes(kFt, fts, sizeof(fts));
        });
        assert(run->res.halted_cleanly);
        const time_t now = time(nullptr);
        tm lt{};
        localtime_r(&now, &lt);
        const int64_t shift = static_cast<int64_t>(lt.tm_gmtoff) * 10000000ll;
        assert(run->U32(kData + 0x00) == 1u && run->U64(kData + 0x200) == static_cast<uint64_t>(static_cast<int64_t>(ft) + shift));
        assert(run->U32(kData + 0x04) == 1u && run->U64(kData + 0x208) == ft); // the pair is its own inverse
        assert(run->U32(kData + 0x08) == (lt.tm_gmtoff >= 0 ? 1u : 0u));       // 1601 + a negative shift fails
        if (lt.tm_gmtoff < 0) assert(run->U32(kData + 0x0C) == 87u);
        // TIME_ZONE_INFORMATION
        auto tz32 = [&](uint32_t off) { return static_cast<int32_t>(run->U32(kTz + off)); };
        auto sys = [&](uint32_t off, int i) { uint16_t v = 0; run->exec.ReadGuestBytes(kTz + off + i * 2u, &v, 2); return static_cast<int>(v); };
        assert(tz32(0) == z.bias);
        const uint32_t id = run->U32(kData + 0x10);
        if (!z.dst) {
            assert(id == 0u && tz32(168) == 0 && sys(68, 1) == 0 && sys(152, 1) == 0);
        } else {
            assert(id == (lt.tm_isdst > 0 ? 2u : 1u));
            assert(tz32(168) == -60 && tz32(84) == 0);
            assert(sys(68, 1) != 0 && sys(152, 1) != 0);
            if (std::strcmp(z.tz, "America/New_York") == 0) {
                // Standard time starts the first Sunday of November at 02:00 (wall clock in daylight time);
                // daylight time starts the second Sunday of March at 02:00.
                assert(sys(68, 1) == 11 && sys(68, 2) == 0 && sys(68, 3) == 1 && sys(68, 4) == 2 && sys(68, 5) == 0);
                assert(sys(152, 1) == 3 && sys(152, 2) == 0 && sys(152, 3) == 2 && sys(152, 4) == 2 && sys(152, 5) == 0);
                assert(sys(4, 0) == 'E' && sys(4, 1) == 'S' && sys(4, 2) == 'T' && sys(4, 3) == 0);
                assert(sys(88, 0) == 'E' && sys(88, 1) == 'D' && sys(88, 2) == 'T');
            } else {
                // Sydney: standard time from the first Sunday of April (03:00 daylight wall clock), daylight time
                // from the first Sunday of October (02:00).
                assert(sys(68, 1) == 4 && sys(68, 2) == 0 && sys(68, 3) == 1 && sys(68, 4) == 3);
                assert(sys(152, 1) == 10 && sys(152, 2) == 0 && sys(152, 3) == 1 && sys(152, 4) == 2);
            }
        }
        if (z.std_name && !z.dst) assert(sys(4, 0) == z.std_name[0]);
    }
    setenv("TZ", "UTC", 1);
    tzset();
    std::cout << "[test_x86_shims_k1] FileTimeToLocalFileTime / LocalFileTimeToFileTime / GetTimeZoneInformation OK.\n";
}

void TestProcessTimes() {
    Program p;
    auto m = p.At(kText);
    m.Call("GetCurrentProcess").Store(kData + 0x80);
    m.Call("GetProcessTimes", {M(kData + 0x80), I(kData + 0x00), I(kData + 0x08), I(kData + 0x10), I(kData + 0x18)}).Store(kData + 0x20);
    m.Call("GetProcessTimes", {I(0), I(kData + 0x00), I(kData + 0x08), I(kData + 0x10), I(kData + 0x18)}).Store(kData + 0x24).StoreLastError(kData + 0x28);
    m.Xor().Ret();
    const time_t before = time(nullptr);
    auto run = Execute(p, NoSeed);
    assert(run->res.halted_cleanly);
    assert(run->U32(kData + 0x20) == 1u);
    const uint64_t created = run->U64(kData + 0x00);
    const uint64_t unix_as_ft = FileTimeOf(1970, 1, 1, 0, 0, 0);
    assert(created > unix_as_ft && created <= unix_as_ft + static_cast<uint64_t>(before + 1) * 10000000ull); // started before the call
    assert(run->U64(kData + 0x08) == 0u);                                   // still running
    assert(run->U64(kData + 0x10) + run->U64(kData + 0x18) > 0u);           // real CPU time (this test process has used some)
    assert(run->U32(kData + 0x24) == 0u && run->U32(kData + 0x28) == 6u);
    std::cout << "[test_x86_shims_k1] GetProcessTimes OK.\n";
}

} // namespace

int main() {
    TestFlsPerThreadAndCallbacks();
    TestFlsSuccessClearsLastError();
    TestTlsPerThreadAndReuse();
    TestExitProcess();
    TestFileTypeFlushAndTimes();
    TestFindFirstFileDates();
    TestFileTimeSystemTime();
    TestTzSpecificLocalTime();
    TestLocalFileTimeAndZone();
    TestProcessTimes();
    std::cout << "[test_x86_shims_k1] all OK.\n";
    return 0;
}
