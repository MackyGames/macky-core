// CreateProcess of a program answered by the host (x64_child_process.hpp), as Age of Mythology: Retold uses it for the Xbox
// sign-in (0x14280fc20): three pipes, STARTF_USESTDHANDLES, two reader threads that end only on ERROR_OPERATION_ABORTED,
// WaitForSingleObject(process, INFINITE), CancelSynchronousIo on both readers. In both thread modes. Also the credentials file.
// The program itself is this same executable, started with "child <what> ...".

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;
using macky::X64ThreadMode;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kCmd = kData, kSi = kData + 0x1000, kPi = kData + 0x1100, kPipes = kData + 0x1200, kOut = kData + 0x1300,
                   kReaders = kData + 0x1400, kBufs = kData + 0x4000, kCred = kData + 0x8000, kText = kData + 0x8100;

int Child(int argc, char** argv) {
    const std::string what = argc > 2 ? argv[2] : "";
    if (what == "answer") { // <url> <target> <type>
        CHECK(argc == 6);
        usleep(50000);
        std::printf("%s?code=1&state=a b", argv[4]);
        std::fflush(stdout);
        if (std::string(argv[5]) != "0") std::fprintf(stderr, "type %s", argv[5]);
        return 7;
    }
    if (what == "cancel") { std::fputs("USER_CANCEL", stdout); return 0; }
    if (what == "long") { std::string s(300000, 'x'); std::fwrite(s.data(), 1, s.size(), stdout); return 0; } // more than a pipe holds
    if (what == "stdin") { char b[64] = {}; const ssize_t n = ::read(0, b, 63); std::printf("%zd:%s", n, b); return 0; }
    if (what == "sleep") { sleep(60); return 0; }
    return 99;
}

struct Guest {
    X64HybridExecutor ex;
    std::string got[2];
    uint32_t reader_errors[2] = {};
    std::function<void(Guest&)> script;

    Guest(X64ThreadMode mode, macky::X64CrtShimConfig cfg) {
        ex.SetThreadMode(mode);
        CHECK(ex.Reset());
        CHECK(ex.MapRegion(kCode, 0x1000, "code"));
        CHECK(ex.MapRegion(kData, 0x10000, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        ex.RegisterImport("TestScript", [this](X64CpuState&, X64HybridExecutor&) { script(*this); return true; });
        ex.RegisterImport("TestReader", [this](X64CpuState& cpu, X64HybridExecutor& e) { Read(e, e.Arg(1)); cpu.gpr[X64CpuState::RAX] = 0; return true; });
        const uint8_t call[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xCA, 0xFF, 0x11, 0x48, 0x83, 0xC4, 0x28, 0xC3}; // rdx = rcx; call [rcx]; ret
        CHECK(ex.WriteMem(kCode, call, sizeof(call)));
    }
    // The game's loop: ReadFile, append; any failure but ERROR_OPERATION_ABORTED reads again.
    void Read(X64HybridExecutor& e, uint64_t block) {
        uint64_t h = 0, i = 0;
        CHECK(e.ReadU64(block + 8, h) && e.ReadU64(block + 16, i));
        const uint64_t read_file = e.AddImportTrampoline("kernel32.dll", "ReadFile"), buf = kBufs + 0x2000 * i, n_va = kReaders + 0x80 + 8 * i;
        for (;;) {
            const uint64_t ok = e.CallGuest(read_file, {h, buf, 0x1000, n_va, 0});
            uint32_t n = 0, err = 0;
            CHECK(e.ReadU32(n_va, n));
            if (ok) {
                std::string s(n, 0);
                CHECK(n == 0 || e.ReadMem(buf, s.data(), n));
                got[i] += s;
                continue;
            }
            CHECK(e.ReadU32(e.Teb() + 0x68, err));
            reader_errors[i] = err;
            if (err != 109) return; // 995; a 109 here would spin for ever, as in the game
        }
    }
    uint64_t K(const char* fn, std::initializer_list<uint64_t> a, const char* dll = "kernel32.dll") {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), a);
        CHECK(!ex.GuestCallFailed());
        return r;
    }
    uint32_t Err() { uint32_t v = 0; CHECK(ex.ReadU32(ex.Teb() + 0x68, v)); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; CHECK(ex.ReadU32(va, v)); return v; }
    uint64_t R64(uint64_t va) { uint64_t v = 0; CHECK(ex.ReadU64(va, v)); return v; }
    void PutA(uint64_t va, const std::string& s) { CHECK(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    void PutW(uint64_t va, const std::u16string& s) { CHECK(ex.WriteMem(va, s.c_str(), 2 * (s.size() + 1))); }
    void Run(std::function<void(Guest&)> s) {
        script = std::move(s);
        CHECK(ex.WriteU64(kReaders + 0x100, ex.AddImportTrampoline("test.dll", "TestScript")));
        ex.Cpu().gpr[X64CpuState::RCX] = kReaders + 0x100;
        const auto r = ex.Run(kCode, 0);
        if (r.reason != X64StopReason::Returned) std::fprintf(stderr, "stopped: %s\n", r.error.c_str());
        CHECK(r.reason == X64StopReason::Returned);
    }
    // Pipes 0..2 (stdin, stdout, stderr): read end at kPipes + 16 i, write end at + 8.
    uint64_t End(int pipe, bool write) { return R64(kPipes + 16 * pipe + (write ? 8 : 0)); }
    uint64_t Start(const std::string& cmd, bool std_handles = true) {
        for (int i = 0; i < 3; ++i) CHECK(K("CreatePipe", {kPipes + 16ull * i, kPipes + 16ull * i + 8, 0, 0}) == 1);
        const std::vector<uint8_t> zero(0x68, 0);
        CHECK(ex.WriteMem(kSi, zero.data(), zero.size()) && ex.WriteMem(kPi, zero.data(), 24));
        ex.WriteU32(kSi, 0x68);
        if (std_handles) {
            ex.WriteU32(kSi + 0x3C, 0x100);
            ex.WriteU64(kSi + 0x50, End(0, false));
            ex.WriteU64(kSi + 0x58, End(1, true));
            ex.WriteU64(kSi + 0x60, End(2, true));
        }
        PutA(kCmd, cmd);
        return K("CreateProcessA", {0, kCmd, 0, 0, 1, 0, 0, 0, kSi, kPi});
    }
    void CloseAll() {
        for (int i = 0; i < 3; ++i) for (bool w : {false, true}) CHECK(K("CloseHandle", {End(i, w)}) == 1);
        CHECK(K("CloseHandle", {R64(kPi)}) == 1 && K("CloseHandle", {R64(kPi + 8)}) == 1);
    }
    // The whole sequence of the game. Returns the exit code.
    uint32_t SignIn(const std::string& cmd) {
        got[0].clear();
        got[1].clear();
        CHECK(Start(cmd) == 1);
        const uint64_t process = R64(kPi);
        CHECK(process && R64(kPi + 8) && process != R64(kPi + 8) && R32(kPi + 16) != 0);
        uint64_t threads[2];
        for (int i = 0; i < 2; ++i) {
            const uint64_t block = kReaders + 0x20 * i;
            ex.WriteU64(block, ex.AddImportTrampoline("test.dll", "TestReader"));
            ex.WriteU64(block + 8, End(i + 1, false));
            ex.WriteU64(block + 16, i);
            threads[i] = K("CreateThread", {0, 0, kCode, block, 0, 0});
            CHECK(threads[i]);
        }
        CHECK(K("WaitForSingleObject", {process, 0xFFFFFFFF}) == 0);
        for (uint64_t t : threads) CHECK(K("CancelSynchronousIo", {t}) == 1);
        for (int i = 0; i < 2; ++i) {
            CHECK(K("WaitForSingleObject", {threads[i], 0xFFFFFFFF}) == 0);
            CHECK(reader_errors[i] == 995);
            CHECK(K("CancelSynchronousIo", {threads[i]}) == 0 && Err() == 1168); // it waits in nothing now
            CHECK(K("CloseHandle", {threads[i]}) == 1);
        }
        CHECK(K("GetExitCodeProcess", {process, kOut}) == 1);
        const uint32_t code = R32(kOut);
        CloseAll();
        CHECK(K("GetExitCodeProcess", {process, kOut}) == 0 && Err() == 6);
        return code;
    }
};

void Process(X64ThreadMode mode, const std::string& self) {
    macky::X64CrtShimConfig cfg;
    cfg.child_programs["testwebclient.exe"] = self;
    cfg.child_programs["gone.exe"] = "/nonexistent/program";
    Guest g(mode, cfg);
    g.Run([&](Guest& s) {
        const std::string exe = "\"C:\\Game Folder\\TestWebClient.exe\" ";
        // The answer arrives whole, stderr apart, and the arguments with their quotes and blanks undone.
        for (int i = 0; i < 5; ++i) {
            CHECK(s.SignIn(exe + "child answer \"https://a.example/x?y=1&z=2\" \"https://b.example/landing\" \"0\"") == 7);
            CHECK(s.got[0] == "https://b.example/landing?code=1&state=a b" && s.got[1].empty());
        }
        CHECK(s.SignIn(exe + "child answer u t 3") == 7 && s.got[0] == "t?code=1&state=a b" && s.got[1] == "type 3");
        CHECK(s.SignIn(exe + "child cancel") == 0 && s.got[0] == "USER_CANCEL");
        CHECK(s.SignIn(exe + "child long") == 0 && s.got[0] == std::string(300000, 'x'));

        // Reads until the pipe breaks: the guest closes its write end, and the last read fails with 109.
        CHECK(s.Start("testwebclient.EXE child stdin") == 1);
        CHECK(s.K("CloseHandle", {s.End(1, true)}) == 1);
        CHECK(s.K("WaitForSingleObject", {s.R64(kPi), 0}) == 0x102); // it waits for its input
        s.PutA(kText, "hola");
        CHECK(s.K("WriteFile", {s.End(0, true), kText, 4, kOut, 0}) == 1);
        std::string text;
        while (s.K("ReadFile", {s.End(1, false), kBufs, 64, kOut, 0}) == 1) {
            char b[65] = {};
            CHECK(s.ex.ReadMem(kBufs, b, s.R32(kOut)));
            text += b;
        }
        CHECK(s.Err() == 109 && text == "4:hola");
        CHECK(s.K("WaitForSingleObject", {s.R64(kPi), 5000}) == 0);

        // Without handles it runs all the same; TerminateProcess ends it with the code asked.
        CHECK(s.Start("TestWebClient.exe child sleep", false) == 1);
        const uint64_t p = s.R64(kPi);
        CHECK(s.K("GetExitCodeProcess", {p, kOut}) == 1 && s.R32(kOut) == 259);
        const uint64_t job = s.K("CreateJobObjectW", {0, 0});
        CHECK(s.K("AssignProcessToJobObject", {job, p}) == 1);
        CHECK(s.K("TerminateProcess", {p, 42}) == 1);
        CHECK(s.K("WaitForSingleObject", {p, 5000}) == 0);
        CHECK(s.K("GetExitCodeProcess", {p, kOut}) == 1 && s.R32(kOut) == 42);
        CHECK(s.K("TerminateProcess", {p, 1}) == 0 && s.Err() == 5);
        s.CloseAll();

        // Not one of the host's programs, or its host program is missing.
        CHECK(s.Start("BattleServer.exe -x") == 0 && s.Err() == 2);
        CHECK(s.Start("gone.exe") == 0 && s.Err() == 2);
        CHECK(s.K("CreateProcessA", {0, kCmd, 0, 0, 0, 0, 0, 0, 0, 0}) == 0 && s.Err() == 87);
        CHECK(s.K("CancelSynchronousIo", {0x1234}) == 0 && s.Err() == 6);
    });
}

// The session survives a restart: another executor over the same file finds the key with the game's prefix filter.
void Credentials() {
    std::string tmpl = (fs::temp_directory_path() / "macky_cred_XXXXXX").string();
    CHECK(::mkdtemp(tmpl.data()));
    macky::X64CrtShimConfig cfg;
    cfg.credentials_path = tmpl + "/new folder/credentials.bin";
    const char* adv = "advapi32.dll";
    auto write = [&](Guest& s, const std::u16string& name, uint32_t persist) {
        const std::vector<uint8_t> zero(80, 0);
        CHECK(s.ex.WriteMem(kCred, zero.data(), 80));
        s.PutW(kText, name);
        s.PutA(kText + 0x200, "blob");
        s.ex.WriteU32(kCred + 0x04, 1);
        s.ex.WriteU64(kCred + 0x08, kText);
        s.ex.WriteU32(kCred + 0x20, 4);
        s.ex.WriteU64(kCred + 0x28, kText + 0x200);
        s.ex.WriteU32(kCred + 0x30, persist);
        CHECK(s.K("CredWriteW", {kCred, 0}, adv) == 1);
    };
    auto count = [&](Guest& s) -> uint32_t {
        s.PutW(kText, u"xbl|*");
        if (s.K("CredEnumerateW", {kText, 0, kOut, kOut + 8}, adv) == 0) { CHECK(s.Err() == 1168); return 0; }
        s.K("CredFree", {s.R64(kOut + 8)}, adv);
        return s.R32(kOut);
    };
    {
        Guest g(X64ThreadMode::Serial, cfg);
        g.Run([&](Guest& s) {
            CHECK(count(s) == 0);
            write(s, u"Xbl|DeviceKey", 2);
            write(s, u"Xbl|Session", 1); // CRED_PERSIST_SESSION: gone with the session
            CHECK(count(s) == 2);
        });
    }
    struct stat st {};
    CHECK(::stat(cfg.credentials_path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK(::stat((tmpl + "/new folder").c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
    {
        Guest g(X64ThreadMode::Serial, cfg);
        g.Run([&](Guest& s) {
            CHECK(count(s) == 1);
            s.PutW(kText, u"Xbl|DeviceKey");
            CHECK(s.K("CredDeleteW", {kText, 1, 0}, adv) == 1); // signing out
        });
    }
    {
        Guest g(X64ThreadMode::Serial, cfg);
        g.Run([&](Guest& s) { CHECK(count(s) == 0); });
    }
    fs::remove_all(tmpl);
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "child") return Child(argc, argv);
    const std::string self = fs::absolute(argv[0]).string();
    Process(X64ThreadMode::Serial, self);
    Process(X64ThreadMode::Concurrent, self);
    Credentials();
    std::printf("test_x64_child_process: ok\n");
    return 0;
}
