// x64 shims: Win32 file/directory operations (CreateDirectory, RemoveDirectory, DeleteFile, CopyFile, MoveFile[Ex], A/W;
// existing CRT module, host read-only outside writable prefixes), CreatePipe + ReadFile + WriteFile + CloseHandle, job
// objects, Toolhelp32 module snapshots (Module32First/Next, W and ANSI), GetOverlappedResult, CancelIo[Ex],
// CancelSynchronousIo, GetExitCodeProcess and DebugBreak, against a host directory mapped as C:\Game (read-only) and
// C:\Save (writable).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace fs = std::filesystem;
using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kPath = kData + 0x000, kPath2 = kData + 0x400, kOut = kData + 0x800, kEntry = kData + 0x1000,
                   kEntryA = kData + 0x2000, kOv = kData + 0x2800, kMsg = kData + 0x3000, kBuf = kData + 0x3400,
                   kArgs = kData + 0x3800;
constexpr uint64_t kSelf = ~0ull;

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
    uint64_t K(const char* fn, std::initializer_list<uint64_t> a) { return Call("kernel32.dll", fn, a); }
    uint32_t Err() { uint32_t v = 0; assert(ex.ReadU32(ex.Teb() + 0x68, v)); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; assert(ex.ReadU32(va, v)); return v; }
    uint64_t R64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    uint16_t R16(uint64_t va) { uint16_t v = 0; assert(ex.ReadMem(va, &v, 2)); return v; }
    void Fill(uint64_t va, size_t n, uint8_t b) { std::vector<uint8_t> v(n, b); assert(ex.WriteMem(va, v.data(), n)); }
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    void PutW(uint64_t va, const std::string& s) {
        std::vector<uint16_t> w;
        for (unsigned char c : s) w.push_back(c);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), w.size() * 2));
    }
    std::string AStr(uint64_t va) { return ex.ReadCString(va, 1024); }
    std::string WStr(uint64_t va) {
        std::string s;
        for (size_t i = 0;; ++i) {
            const uint16_t c = R16(va + 2 * i);
            if (!c) break;
            s.push_back(static_cast<char>(c));
        }
        return s;
    }
};

void Touch(const fs::path& p, const std::string& text = "x") {
    std::ofstream f(p, std::ios::binary);
    f << text;
}

std::string ReadAll(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

} // namespace

int main() {
    // ---- temp tree: game (mapped read-only to C:\Game) and save (mapped writable to C:\Save) ----
    std::string tmpl = (fs::temp_directory_path() / "macky_x64_ops_XXXXXX").string();
    assert(::mkdtemp(tmpl.data()) != nullptr);
    const fs::path root = tmpl, game = root / "game", save = root / "save";
    fs::create_directories(game / "sub");
    fs::create_directories(save / "empty");
    Touch(game / "data.bin", "0123456789");
    Touch(game / "run.exe", "MZ");
    Touch(game / "sub" / "inner.txt", "hello");
    Touch(save / "slot1.sav", "save");
    Touch(save / "exists.txt", "old");
    Touch(save / "ro.txt", "readonly");
    fs::permissions(save / "ro.txt", fs::perms::owner_read, fs::perm_options::replace);

    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.path_map.emplace_back("C:\\Game", game.string());
    cfg.path_map.emplace_back("C:\\Save", save.string());
    cfg.writable_prefixes.push_back("C:\\Save");
    Guest g(cfg);

    // ============================== file and directory operations (CRT module, read-only rule) ==============================
    {
        // CreateDirectoryW / A: created in the writable prefix; already exists (183); missing parent (3); read-only (5).
        g.PutW(kPath, "C:\\Save\\newdir");
        assert(g.K("CreateDirectoryW", {kPath, 0}) == 1 && fs::is_directory(save / "newdir"));
        assert(g.K("CreateDirectoryW", {kPath, 0}) == 0 && g.Err() == 183);
        g.PutA(kPath2, "C:\\Save\\newdirA");
        assert(g.K("CreateDirectoryA", {kPath2, 0}) == 1 && fs::is_directory(save / "newdirA"));
        g.PutW(kPath, "C:\\Save\\missing\\sub");
        assert(g.K("CreateDirectoryW", {kPath, 0}) == 0 && g.Err() == 3);
        g.PutW(kPath, "C:\\Game\\rogue");
        assert(g.K("CreateDirectoryW", {kPath, 0}) == 0 && g.Err() == 5 && !fs::exists(game / "rogue"));

        // RemoveDirectoryW / A: empty directory removed; missing (2); not empty (145); read-only (5).
        g.PutW(kPath, "C:\\Save\\empty");
        assert(g.K("RemoveDirectoryW", {kPath, 0}) == 1 && !fs::exists(save / "empty"));
        assert(g.K("RemoveDirectoryW", {kPath, 0}) == 0 && g.Err() == 2);
        Touch(save / "newdir" / "f.txt");
        g.PutW(kPath, "C:\\Save\\newdir");
        assert(g.K("RemoveDirectoryW", {kPath, 0}) == 0 && g.Err() == 145 && fs::exists(save / "newdir"));
        g.PutA(kPath2, "C:\\Save\\newdirA");
        assert(g.K("RemoveDirectoryA", {kPath2, 0}) == 1 && !fs::exists(save / "newdirA"));
        g.PutW(kPath, "C:\\Game\\sub");
        assert(g.K("RemoveDirectoryW", {kPath, 0}) == 0 && g.Err() == 5 && fs::exists(game / "sub"));

        // DeleteFileW / A: writable file deleted; missing (2); install dir (5); read-only attribute in the save dir (5).
        g.PutW(kPath, "C:\\Save\\slot1.sav");
        assert(g.K("DeleteFileW", {kPath, 0}) == 1 && !fs::exists(save / "slot1.sav"));
        assert(g.K("DeleteFileW", {kPath, 0}) == 0 && g.Err() == 2);
        g.PutW(kPath, "C:\\Game\\data.bin");
        assert(g.K("DeleteFileW", {kPath, 0}) == 0 && g.Err() == 5 && fs::exists(game / "data.bin"));
        g.PutA(kPath2, "C:\\Game\\run.exe");
        assert(g.K("DeleteFileA", {kPath2, 0}) == 0 && g.Err() == 5 && fs::exists(game / "run.exe"));
        g.PutW(kPath, "C:\\Save\\ro.txt");
        assert(g.K("DeleteFileW", {kPath, 0}) == 0 && g.Err() == 5 && fs::exists(save / "ro.txt"));

        // CopyFileW / A: from the read-only install dir into the save dir (allowed), bFailIfExists (80), into the
        // read-only install dir (5, nothing created).
        g.PutW(kPath, "C:\\Game\\data.bin");
        g.PutW(kPath2, "C:\\Save\\copy.bin");
        assert(g.K("CopyFileW", {kPath, kPath2, 0}) == 1 && ReadAll(save / "copy.bin") == "0123456789");
        assert(g.K("CopyFileW", {kPath, kPath2, 1}) == 0 && g.Err() == 80);
        g.PutA(kPath, "C:\\Save\\copy.bin");
        g.PutA(kPath2, "C:\\Save\\copyA.bin");
        assert(g.K("CopyFileA", {kPath, kPath2, 1}) == 1 && fs::exists(save / "copyA.bin"));
        g.PutW(kPath, "C:\\Game\\data.bin");
        g.PutW(kPath2, "C:\\Game\\copy2.bin");
        assert(g.K("CopyFileW", {kPath, kPath2, 0}) == 0 && g.Err() == 5 && !fs::exists(game / "copy2.bin"));

        // MoveFileW / A and MoveFileExW / A: rename inside the save dir; moving out of or into the read-only install dir
        // is ERROR_ACCESS_DENIED and leaves both files where they were; no replace without MOVEFILE_REPLACE_EXISTING (183);
        // with it (1) the destination is overwritten; MOVEFILE_COPY_ALLOWED (2) is accepted.
        g.PutW(kPath, "C:\\Save\\copy.bin");
        g.PutW(kPath2, "C:\\Save\\moved.bin");
        assert(g.K("MoveFileW", {kPath, kPath2, 0}) == 1 && fs::exists(save / "moved.bin") && !fs::exists(save / "copy.bin"));
        g.PutA(kPath, "C:\\Save\\copyA.bin");
        g.PutA(kPath2, "C:\\Save\\movedA.bin");
        assert(g.K("MoveFileA", {kPath, kPath2, 0}) == 1 && fs::exists(save / "movedA.bin") && !fs::exists(save / "copyA.bin"));
        g.PutW(kPath, "C:\\Game\\data.bin");
        g.PutW(kPath2, "C:\\Save\\stolen.bin");
        assert(g.K("MoveFileW", {kPath, kPath2, 0}) == 0 && g.Err() == 5 && fs::exists(game / "data.bin") && !fs::exists(save / "stolen.bin"));
        g.PutW(kPath, "C:\\Save\\moved.bin");
        g.PutW(kPath2, "C:\\Game\\back.bin");
        assert(g.K("MoveFileW", {kPath, kPath2, 0}) == 0 && g.Err() == 5 && fs::exists(save / "moved.bin"));
        g.PutW(kPath, "C:\\Save\\moved.bin");
        g.PutW(kPath2, "C:\\Save\\movedA.bin");
        assert(g.K("MoveFileW", {kPath, kPath2, 0}) == 0 && g.Err() == 183); // ERROR_ALREADY_EXISTS
        assert(g.K("MoveFileExW", {kPath, kPath2, 1}) == 1 && fs::exists(save / "movedA.bin") && !fs::exists(save / "moved.bin"));
        assert(ReadAll(save / "movedA.bin") == "0123456789");
        g.PutA(kPath, "C:\\Save\\movedA.bin");
        g.PutA(kPath2, "C:\\Save\\final.bin");
        assert(g.K("MoveFileExA", {kPath, kPath2, 2}) == 1 && fs::exists(save / "final.bin") && !fs::exists(save / "movedA.bin"));
        g.PutW(kPath, "C:\\Save\\final.bin");
        g.PutW(kPath2, "C:\\Save\\final2.bin");
        assert(g.K("MoveFileExW", {kPath, kPath2, 0x100}) == 0 && g.Err() == 87 && fs::exists(save / "final.bin"));
    }

    // ============================== CreatePipe + WriteFile + ReadFile + CloseHandle ==============================
    {
        assert(g.K("CreatePipe", {kArgs, 0, 0, 0}) == 0 && g.Err() == 87);
        g.ex.WriteU64(kArgs, 0);
        g.ex.WriteU64(kArgs + 8, 0);
        assert(g.K("CreatePipe", {kArgs, kArgs + 8, 0, 0}) == 1);
        const uint64_t hRead = g.R64(kArgs), hWrite = g.R64(kArgs + 8);
        assert(hRead != 0 && hWrite != 0 && hRead != hWrite && hRead != ~0ull && hWrite != ~0ull);

        g.PutA(kMsg, "hello");
        g.ex.WriteU32(kOut, 0);
        assert(g.K("WriteFile", {hWrite, kMsg, 5, kOut, 0}) == 1 && g.R32(kOut) == 5);
        g.Fill(kBuf, 16, 0);
        g.ex.WriteU32(kOut, 0);
        assert(g.K("ReadFile", {hRead, kBuf, 5, kOut, 0}) == 1 && g.R32(kOut) == 5 && g.AStr(kBuf) == "hello");

        // Each end carries its access right: the read end cannot write, the write end cannot read.
        assert(g.K("WriteFile", {hRead, kMsg, 5, kOut, 0}) == 0 && g.Err() == 5);
        assert(g.K("ReadFile", {hWrite, kBuf, 5, kOut, 0}) == 0 && g.Err() == 5);

        // GetOverlappedResult: bytes transferred come from OVERLAPPED.InternalHigh (+0x08).
        g.ex.WriteU64(kOv, 0);
        g.ex.WriteU64(kOv + 8, 7);
        g.ex.WriteU32(kOut, 0);
        assert(g.K("GetOverlappedResult", {hRead, kOv, kOut, 1}) == 1 && g.R32(kOut) == 7);
        assert(g.K("GetOverlappedResult", {0, kOv, kOut, 0}) == 0 && g.Err() == 6);
        assert(g.K("GetOverlappedResult", {hRead, 0, kOut, 0}) == 0 && g.Err() == 87);
        assert(g.K("GetOverlappedResult", {hRead, kOv, 0, 0}) == 0 && g.Err() == 87);

        // CancelIo / CancelIoEx: nothing is ever pending. CancelSynchronousIo takes a thread (x64_child_process tests the rest).
        assert(g.K("CancelIo", {hRead}) == 1);
        assert(g.K("CancelIoEx", {hRead, kOv}) == 1);
        assert(g.K("CancelSynchronousIo", {kSelf}) == 0 && g.Err() == 6);
        assert(g.K("CancelSynchronousIo", {~1ull}) == 0 && g.Err() == 1168);

        // Closing the write end breaks the pipe: the next read fails with ERROR_BROKEN_PIPE and 0 bytes.
        assert(g.K("CloseHandle", {hWrite}) == 1);
        assert(g.K("CloseHandle", {hWrite}) == 0 && g.Err() == 6);
        g.ex.WriteU32(kOut, 0xFFFFFFFFu);
        assert(g.K("ReadFile", {hRead, kBuf, 4, kOut, 0}) == 0 && g.Err() == 109 && g.R32(kOut) == 0);
        assert(g.K("CloseHandle", {hRead}) == 1);
        // A closed handle is no longer valid for GetOverlappedResult.
        assert(g.K("GetOverlappedResult", {hRead, kOv, kOut, 0}) == 0 && g.Err() == 6);

        // Writing to a pipe whose read end is closed reports ERROR_BROKEN_PIPE instead of killing the host (SIGPIPE).
        g.ex.WriteU64(kArgs, 0);
        g.ex.WriteU64(kArgs + 8, 0);
        assert(g.K("CreatePipe", {kArgs, kArgs + 8, 0, 0}) == 1);
        const uint64_t r2 = g.R64(kArgs), w2 = g.R64(kArgs + 8);
        assert(g.K("CloseHandle", {r2}) == 1);
        assert(g.K("WriteFile", {w2, kMsg, 5, kOut, 0}) == 0 && g.Err() == 109);
        assert(g.K("CloseHandle", {w2}) == 1);
    }

    // ============================== job objects ==============================
    {
        const uint64_t job = g.K("CreateJobObjectW", {0, 0});
        assert(job != 0 && job != ~0ull);
        g.Fill(kBuf, 144, 0);
        assert(g.K("SetInformationJobObject", {job, 9, kBuf, 144}) == 1);
        assert(g.K("SetInformationJobObject", {0xDEAD, 9, kBuf, 144}) == 0 && g.Err() == 6);
        assert(g.K("SetInformationJobObject", {job, 9, 0, 144}) == 0 && g.Err() == 998);
        assert(g.K("AssignProcessToJobObject", {job, kSelf}) == 1);
        assert(g.K("AssignProcessToJobObject", {job, 0x123456}) == 0 && g.Err() == 6);
        assert(g.K("AssignProcessToJobObject", {0xDEAD, kSelf}) == 0 && g.Err() == 6);

        const uint64_t jobA = g.K("CreateJobObjectA", {0, 0});
        assert(jobA != 0 && jobA != ~0ull && jobA != job);
        assert(g.K("AssignProcessToJobObject", {jobA, kSelf}) == 1);
        // A job handle is live but is not a process handle: GetExitCodeProcess rejects it.
        assert(g.K("GetExitCodeProcess", {jobA, kOut}) == 0 && g.Err() == 6);
        assert(g.K("CloseHandle", {jobA}) == 1);

        assert(g.K("CloseHandle", {job}) == 1);
        assert(g.K("AssignProcessToJobObject", {job, kSelf}) == 0 && g.Err() == 6);
        assert(g.K("SetInformationJobObject", {job, 9, kBuf, 144}) == 0 && g.Err() == 6);
    }

    // ============================== Toolhelp32 module snapshots ==============================
    {
        assert(g.ex.AddLoaderModule("user32.dll") != 0);
        assert(g.K("CreateToolhelp32Snapshot", {0x02, 0}) == ~0ull && g.Err() == 87);       // SNAPPROCESS not modelled
        assert(g.K("CreateToolhelp32Snapshot", {0x08, 0x9999}) == ~0ull && g.Err() == 87);  // another pid
        const uint64_t snap = g.K("CreateToolhelp32Snapshot", {0x08 | 0x10, 0});
        assert(snap != 0 && snap != ~0ull);

        std::vector<std::string> names{"game.exe"};
        for (uint64_t b : g.ex.LoaderModuleBases()) {
            if (b == g.ex.ImageBase()) continue;
            names.push_back(g.ex.LoaderModuleName(b));
        }
        assert(names.size() >= 5 && names[1] == "ntdll.dll");

        // MODULEENTRY32W (1080 bytes): dwSize, ids, usage counters, base, size, hModule, szModule, szExePath.
        g.ex.WriteU32(kEntry, 1080);
        g.Fill(kEntry + 4, 1076, 0xAA);
        assert(g.K("Module32FirstW", {snap, kEntry}) == 1);
        assert(g.R32(kEntry) == 1080);
        assert(g.R32(kEntry + 0x04) == 1);
        assert(g.R32(kEntry + 0x08) == 0x1000);
        assert(g.R32(kEntry + 0x0C) == 0xFFFF && g.R32(kEntry + 0x10) == 0xFFFF);
        assert(g.R64(kEntry + 0x18) == g.ex.ImageBase());
        assert(g.R32(kEntry + 0x20) == static_cast<uint32_t>(g.ex.ImageSize()));
        assert(g.R64(kEntry + 0x28) == g.ex.ImageBase());
        assert(g.WStr(kEntry + 0x30) == "game.exe");
        assert(g.WStr(kEntry + 0x230) == "C:\\Game\\game.exe");
        assert(g.R32(kEntry + 0x430) == 0); // the whole 1080-byte structure was written

        size_t idx = 1;
        for (;;) {
            g.ex.WriteU32(kEntry, 1080);
            if (!g.K("Module32NextW", {snap, kEntry})) break;
            assert(idx < names.size());
            assert(g.WStr(kEntry + 0x30) == names[idx]);
            assert(g.WStr(kEntry + 0x230) == "C:\\Windows\\System32\\" + names[idx]);
            assert(g.R32(kEntry + 0x04) == idx + 1);
            assert(g.R64(kEntry + 0x18) == g.ex.LoaderModuleBase(names[idx]));
            assert(g.R64(kEntry + 0x28) == g.ex.LoaderModuleBase(names[idx]));
            assert(g.R32(kEntry + 0x20) == 0x100000); // synthetic module SizeOfImage
            ++idx;
        }
        assert(idx == names.size());
        assert(g.Err() == 18); // ERROR_NO_MORE_FILES

        // MODULEENTRY32 ANSI (568 bytes).
        g.ex.WriteU32(kEntryA, 568);
        g.Fill(kEntryA + 4, 564, 0xAA);
        assert(g.K("Module32First", {snap, kEntryA}) == 1);
        assert(g.R32(kEntryA) == 568);
        assert(g.R32(kEntryA + 0x04) == 1);
        assert(g.AStr(kEntryA + 0x30) == "game.exe");
        assert(g.AStr(kEntryA + 0x130) == "C:\\Game\\game.exe");
        g.ex.WriteU32(kEntryA, 568);
        assert(g.K("Module32Next", {snap, kEntryA}) == 1 && g.AStr(kEntryA + 0x30) == names[1]);

        // dwSize smaller than the structure and a dead snapshot handle.
        g.ex.WriteU32(kEntryA, 100);
        assert(g.K("Module32First", {snap, kEntryA}) == 0 && g.Err() == 87);
        g.ex.WriteU32(kEntry, 1080);
        assert(g.K("Module32FirstW", {0xDEAD, kEntry}) == 0 && g.Err() == 6);
        assert(g.K("Module32FirstW", {snap, 0}) == 0 && g.Err() == 87);
        assert(g.K("CloseHandle", {snap}) == 1);
        assert(g.K("Module32FirstW", {snap, kEntry}) == 0 && g.Err() == 6);
    }

    // ============================== GetExitCodeProcess and DebugBreak ==============================
    {
        g.ex.WriteU32(kOut, 0);
        assert(g.K("GetExitCodeProcess", {kSelf, kOut}) == 1 && g.R32(kOut) == 259); // STILL_ACTIVE
        g.ex.WriteU32(kOut, 0);
        assert(g.K("GetExitCodeProcess", {0xDEAD, kOut}) == 0 && g.Err() == 6);
        assert(g.K("GetExitCodeProcess", {kSelf, 0}) == 0 && g.Err() == 87);

        // DebugBreak never traps the host: logs once to stderr and returns cleanly.
        g.K("DebugBreak", {});
        g.K("DebugBreak", {});

        // CreateProcessW/A of a program the host does not answer for: FALSE + ERROR_FILE_NOT_FOUND (2).
        g.PutW(kPath, "helper.exe");
        assert(g.K("CreateProcessW", {kPath, 0, 0, 0, 0, 0, 0, 0, kEntry, kEntryA}) == 0 && g.Err() == 2);
        g.PutA(kPath, "helper.exe --arg");
        assert(g.K("CreateProcessA", {0, kPath, 0, 0, 0, 0, 0, 0, kEntry, kEntryA}) == 0 && g.Err() == 2);

        // QueueUserAPC validates handles/callbacks; TerminateThread rejects invalid handles (real thread kill tested in x64_hybrid).
        assert(g.K("QueueUserAPC", {0x140001000ull, kSelf, 0}) == 1);
        assert(g.K("QueueUserAPC", {0, kSelf, 0}) == 0 && g.Err() == 87);
        assert(g.K("TerminateThread", {0, 0}) == 0 && g.Err() == 6);
        assert(g.K("DisableThreadLibraryCalls", {0x140000000ull}) == 1);
        assert(g.K("DisableThreadLibraryCalls", {0}) == 0 && g.Err() == 6);

        // CredWriteW / CredEnumerateW / CredDeleteW / CredFree (XAL prefix* lookup).
        const uint64_t cred_buf = kBuf, target_va = kPath, blob_va = kMsg, cnt_va = kOut, arr_va = kArgs;
        g.PutW(target_va, "Xbl|DeviceKey");
        g.ex.WriteMem(blob_va, "KEY!", 4);
        g.Fill(cred_buf, 80, 0);
        g.ex.WriteU32(cred_buf + 0x04, 1); // CRED_TYPE_GENERIC
        g.ex.WriteU64(cred_buf + 0x08, target_va);
        g.ex.WriteU32(cred_buf + 0x20, 4);
        g.ex.WriteU64(cred_buf + 0x28, blob_va);
        g.ex.WriteU32(cred_buf + 0x30, 2); // CRED_PERSIST_LOCAL_MACHINE
        assert(g.K("CredWriteW", {cred_buf, 0}) == 1);
        g.PutW(target_va, "xbl|*");
        assert(g.K("CredEnumerateW", {target_va, 0, cnt_va, arr_va}) == 1);
        assert(g.R32(cnt_va) == 1);
        const uint64_t list_va = g.R64(arr_va);
        assert(list_va != 0);
        const uint64_t c0 = g.R64(list_va);
        assert(g.WStr(g.R64(c0 + 0x08)) == "Xbl|DeviceKey");
        assert(g.R32(c0 + 0x20) == 4);
        g.K("CredFree", {list_va});
        g.PutW(target_va, "Xbl|DeviceKey");
        assert(g.K("CredDeleteW", {target_va, 1, 0}) == 1);
        g.PutW(target_va, "xbl|*");
        assert(g.K("CredEnumerateW", {target_va, 0, cnt_va, arr_va}) == 0 && g.Err() == 1168);
    }

    fs::remove_all(root);
    std::printf("test_x64_win32_ops: ok\n");
    return 0;
}
