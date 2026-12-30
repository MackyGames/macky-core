// The preparation as one list of steps (macky/step_list.hpp), with a synthetic x64 game: an exe whose last function is
// "encrypted" on disk and a DLL. This program is also the helper: it is started, paused (SIGTERM) and killed
// (SIGKILL) in every step, started again, and nothing that was finished may be done twice.
//   test_step_list <macky_recomp>            the test
//   test_step_list --helper <folder> <macky_recomp>
#include "macky/image_snapshot.hpp"
#include "macky/install.hpp"
#include "macky/job_gate.hpp"
#include "macky/prepare_x64.hpp"
#include "macky/step_list.hpp"

#include <signal.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;
using namespace macky;
extern char** environ;

namespace {

constexpr int kFunctions = 8, kFiles = 12, kPictures = 8;
constexpr uint64_t kBase = 0x140000000ull;
constexpr uint32_t kFunctionRva = 0x1000;

void Nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void Write(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
std::string Read(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}
int Count(const std::string& text, const std::string& what) {
    int n = 0;
    for (size_t i = 0; (i = text.find(what, i)) != std::string::npos; i += what.size()) ++n;
    return n;
}

// PE32+ with kFunctions functions `mov eax, first+i; ret`, each with its .pdata entry.
std::string BuildPe(bool dll, uint32_t first, bool last_encrypted) {
    std::string f(0x1000, '\0');
    const auto put = [&](size_t off, auto v) { std::memcpy(&f[off], &v, sizeof v); };
    put(0, uint16_t{0x5A4D}), put(0x3C, uint32_t{0x80}), put(0x80, uint32_t{0x4550});
    put(0x84, uint16_t{0x8664}), put(0x86, uint16_t{4}), put(0x94, uint16_t{240}), put(0x96, uint16_t(dll ? 0x2022 : 0x22));
    const size_t opt = 0x98;
    put(opt, uint16_t{0x20B}), put(opt + 16, kFunctionRva), put(opt + 24, dll ? uint64_t{0x180000000ull} : kBase);
    put(opt + 32, uint32_t{0x1000}), put(opt + 36, uint32_t{0x200}), put(opt + 56, uint32_t{0x5000}), put(opt + 60, uint32_t{0x400});
    put(opt + 68, uint16_t{2}), put(opt + 72, uint64_t{0x100000}), put(opt + 80, uint64_t{0x1000}), put(opt + 108, uint32_t{16});
    put(opt + 112 + 3 * 8, uint32_t{0x3000}), put(opt + 116 + 3 * 8, uint32_t{kFunctions * 12});
    put(opt + 112 + 5 * 8, uint32_t{0x4000}), put(opt + 116 + 5 * 8, uint32_t{12});
    const char* names[] = {".text", ".rdata", ".pdata", ".reloc"};
    const uint32_t kinds[] = {0x60000020, 0x40000040, 0x40000040, 0x42000040};
    for (uint32_t i = 0; i < 4; ++i) {
        const size_t s = opt + 240 + i * 40;
        std::memcpy(&f[s], names[i], std::strlen(names[i]));
        put(s + 8, uint32_t{0x200}), put(s + 12, 0x1000 * (i + 1)), put(s + 16, uint32_t{0x200}), put(s + 20, 0x400 + 0x200 * i), put(s + 36, kinds[i]);
    }
    for (uint32_t i = 0; i < kFunctions; ++i) {
        const size_t code = 0x400 + i * 16;
        std::memset(&f[code], 0xCC, 16);
        f[code] = '\xB8', put(code + 1, first + i), f[code + 5] = '\xC3';
        if (last_encrypted && i == kFunctions - 1) std::memcpy(&f[code], "\xD5\x08\x5A\x2C\x9F\x06", 6);
        put(0x800 + i * 12, kFunctionRva + i * 16), put(0x804 + i * 12, kFunctionRva + i * 16 + 16), put(0x808 + i * 12, uint32_t{0x2100});
    }
    put(0xA00, uint32_t{0x2000}), put(0xA04, uint32_t{12});
    return f;
}

struct Places {
    fs::path root, store, game, state, log, snapshot;
    explicit Places(const fs::path& r)
        : root(r), store(r / "store"), game(r / "game"), state(r / "state"), log(r / "log.txt"), snapshot(r / "state/exe.snap") {}
};

// ---- the helper ----

int Helper(const Places& at, const std::string& recomp) {
    steps::InstallStopSignals();
    const auto note = [&](const std::string& what) { std::ofstream(at.log, std::ios::app) << what << "\n"; };
    const std::string exe = (at.game / "game.exe").string(), dll = (at.game / "sound.dll").string();

    steps::StepList list((at.state / "prepare").string());
    steps::Step copy{"copy", {}, {}, {}};
    copy.key = [&] { return prepare::Sha256FileHex((at.store / "game.exe").string()) + prepare::Sha256FileHex((at.store / "sound.dll").string()); };
    copy.present = [&] {
        install::Marker m;
        return install::ReadMarker(at.game.string(), &m) && m.complete;
    };
    copy.run = [&](const steps::Report& report) {
        const auto r = install::CopyGame(at.store.string(), at.game.string(), {"test", "pc", at.store.string(), false}, [&](const install::Progress& p) {
            report(p.done, p.total, p.current);
            Nap(110);
            return !steps::StopRequested();
        });
        if (r == install::Result::Cancelled) return steps::StepEnd::Stop();
        return r == install::Result::Ok ? steps::StepEnd::Ok() : steps::StepEnd::Fail(install::ResultName(r));
    };
    list.Add(copy);

    list.Add({"tools", {}, [] { return prepare::DetectToolchain().available; }, [](const steps::Report&) { return steps::StepEnd::Fail("tools_missing"); }});

    steps::Step capture{"capture", {}, {}, {}};
    capture.key = [&] { return prepare::Sha256FileHex(exe); };
    capture.present = [&] { return fs::exists(at.snapshot); };
    capture.run = [&](const steps::Report& report) {  // cannot continue from the middle: it starts again
        note("capture");
        for (uint64_t i = 0; i < 10; ++i) {
            report(i, 0, "");
            Nap(50);
            if (steps::StopRequested()) return steps::StepEnd::Stop();
        }
        ImageSnapshot snap;
        snap.image_base = kBase;
        snap.ranges.push_back({kFunctionRva + (kFunctions - 1) * 16, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3}});
        return WriteImageSnapshot(at.snapshot.string(), snap) ? steps::StepEnd::Ok() : steps::StepEnd::Fail("write_error");
    };
    list.Add(capture);

    prepare::X64Options o;
    o.helper_path = recomp;
    o.modules_dir = (at.state / "modules").string();
    o.work_dir = (at.state / "prepare/work").string();
    o.sources = {{dll, true, ""}, {exe, false, at.snapshot.string()}};
    o.recomp_args = {"--chunk-funcs", "1"};
    o.jobs = 2;
    o.detect_toolchain = [&] {  // a compiler that says what it was asked for, and is slow enough to be interrupted
        prepare::ToolchainInfo t = prepare::DetectToolchain();
        const std::string cxx = (at.root / "slow-clang.sh").string();
        Write(cxx, "#!/bin/sh\nfor a; do case \"$a\" in */chunk_*.cpp|*/dispatch.cpp) echo \"compile $a\" >> '" + at.log.string() + "';; esac; done\nsleep 0.4\nexec '" + t.cxx + "' \"$@\"\n");
        fs::permissions(cxx, fs::perms::owner_all);
        t.cxx = cxx;
        return t;
    };
    list.Add(prepare::X64TranslateStep(o));

    steps::Step graphics{"graphics", {}, {}, {}};
    graphics.key = [&] { return std::string("converter-1"); };
    graphics.run = [&](const steps::Report& report) {
        for (uint64_t i = 0; i < kPictures; ++i) {
            const fs::path p = at.state / "shaders" / std::to_string(i);
            if (!fs::exists(p)) {
                if (steps::StopRequested()) return steps::StepEnd::Stop();
                note("shader " + std::to_string(i));
                Nap(110);
                Write(p.string() + ".tmp", "x");
                fs::rename(p.string() + ".tmp", p);
            }
            report(i + 1, kPictures, "");
        }
        return steps::StepEnd::Ok();
    };
    list.Add(graphics);
    steps::Writer out;
    return static_cast<int>(list.Run(out));
}

// ---- the test ----

struct Child {
    pid_t pid = 0;
    std::FILE* lines = nullptr;
    std::string all;

    Child(const std::string& self, const Places& at, const std::string& recomp) {
        int fd[2];
        assert(::pipe(fd) == 0);
        ::fcntl(fd[0], F_SETFD, FD_CLOEXEC);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, fd[1], 1);
        posix_spawn_file_actions_addclose(&fa, fd[1]);
        const std::string root = at.root.string();
        const char* argv[] = {self.c_str(), "--helper", root.c_str(), recomp.c_str(), nullptr};
        assert(posix_spawn(&pid, self.c_str(), &fa, nullptr, const_cast<char* const*>(argv), environ) == 0);
        posix_spawn_file_actions_destroy(&fa);
        ::close(fd[1]);
        lines = ::fdopen(fd[0], "r");
    }
    // The next line; "" at the end.
    std::string Next() {
        char buf[4096];
        const std::string line = std::fgets(buf, sizeof buf, lines) ? buf : "";
        all += line;
        return line;
    }
    bool Until(const std::string& what) {
        for (std::string l = Next(); !l.empty(); l = Next())
            if (l.find(what) != std::string::npos) return true;
        return false;
    }
    int End() {  // exit code, or -signal
        while (!Next().empty()) {}
        std::fclose(lines);
        int status = 0;
        ::waitpid(pid, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    }
};

void MakeGame(const Places& at) {
    Write(at.store / "game.exe", BuildPe(false, 0, true));
    Write(at.store / "sound.dll", BuildPe(true, 100, false));
    for (int i = 0; i < kFiles; ++i) Write(at.store / ("data/" + std::to_string(i) + ".bar"), std::string(5000, static_cast<char>('a' + i)));
}

std::map<std::string, ino_t> Whole(const fs::path& dir) {  // finished files and which file each one is
    std::map<std::string, ino_t> found;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        struct stat st {};
        const std::string p = it->path().string();
        if (::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && p.find(".macky-") == std::string::npos) found[p] = st.st_ino;
    }
    return found;
}
std::set<std::string> Objects(const fs::path& dir) {
    std::set<std::string> found;
    for (const auto& [p, ino] : Whole(dir))
        if (fs::path(p).extension() == ".o") found.insert(fs::path(p).replace_extension(".cpp").string());
    return found;
}

void StoppedInEveryStep(const std::string& self, const fs::path& root, const std::string& recomp, int sig) {
    const Places at(root);
    MakeGame(at);
    const std::vector<std::pair<const char*, const char*>> stops = {
        {"copy", "\"done\":15"}, {"capture", "\"running\""}, {"translate", "sound.dll"}, {"translate", "game.exe"}, {"graphics", "\"done\":3"}};
    for (const auto& [step, when] : stops) {
        const auto copied = Whole(at.game);
        Child c(self, at, recomp);
        const std::string mark = std::string("\"step\":\"") + step + "\"";
        std::string line;
        do line = c.Next();
        while (!line.empty() && (line.find(mark) == std::string::npos || line.find(when) == std::string::npos));
        if (line.empty()) std::cerr << "never saw " << step << " " << when << "\n" << c.all;
        assert(!line.empty());
        steps::StepList beside((at.state / "prepare").string());  // another launcher that opens meanwhile
        steps::Step missing;
        missing.name = "missing", missing.present = [] { return false; };
        beside.Add(missing);
        assert(beside.Describe().Json().find("\"run\":\"working\"") != std::string::npos);
        if (std::string(step) == "translate") Nap(900);  // some parts are done, some are being compiled
        ::kill(c.pid, sig);
        const int end = c.End();
        if (end != (sig == SIGTERM ? 2 : -SIGKILL)) std::cerr << "end " << end << "\n" << c.all;
        assert(end == (sig == SIGTERM ? 2 : -SIGKILL));
        assert(beside.Describe().Json().find("\"run\":\"stopped\"") != std::string::npos);
        if (sig == SIGTERM) assert(c.all.find(mark + ",\"state\":\"cancelled\"") != std::string::npos);
        for (const auto& [p, ino] : copied) assert(Whole(at.game).at(p) == ino);  // no file copied twice
        if (std::string(step) == "translate") {
            Nap(400);  // the builder ends with its helper, killed or not
            const auto parts = Objects(at.state / "prepare/work");
            const size_t before = Read(at.log).size();
            assert(!parts.empty() && parts.size() < kFunctions);
            Child again(self, at, recomp);
            assert(again.Until(when));
            Nap(900);
            ::kill(again.pid, sig);
            again.End();
            Nap(400);
            const std::string asked = Read(at.log).substr(before);
            assert(asked.find("compile ") != std::string::npos);
            for (const auto& p : parts) assert(asked.find("compile " + p + "\n") == std::string::npos);
        }
    }
    Child last(self, at, recomp);
    const int end = last.End();
    if (end != 0) std::cerr << last.all;
    assert(end == 0 && last.all.find("{\"result\":\"ready\"}") != std::string::npos);
    const std::string log = Read(at.log);
    assert(Count(log, "capture\n") >= 1 && Count(log, "capture\n") <= 2);  // the one that was stopped (it may not have begun) and the good one
    for (int i = 0; i < kPictures; ++i) assert(Count(log, "shader " + std::to_string(i) + "\n") <= 2);
    assert(Count(log, "shader ") <= kPictures + 1);  // at most the one it was working on
    assert(!fs::exists(at.state / "prepare/work") || fs::is_empty(at.state / "prepare/work"));

    // Ready: nothing runs again. A changed DLL: only that DLL. A deleted module: only that module.
    Child ready(self, at, recomp);
    assert(ready.End() == 0 && Count(ready.all, "\n") == 2 && Read(at.log) == log);
    Write(at.store / "sound.dll", BuildPe(true, 200, false));
    fs::remove(at.game / "sound.dll");
    Child update(self, at, recomp);
    assert(update.End() == 0);
    const std::string more = Read(at.log).substr(log.size());
    assert(Count(more, "sound-") > 0 && Count(more, "game-") == 0 && Count(more, "capture") == 0 && Count(more, "shader") == 0);
    size_t modules = 0;
    for (const auto& e : fs::directory_iterator(at.state / "modules")) modules += e.path().extension() == ".dylib";
    assert(modules == 2);  // the module of the old DLL is gone
}

void TwoAtOnce(const std::string& self, const fs::path& root, const std::string& recomp) {
    const Places at(root);
    MakeGame(at);
    Child first(self, at, recomp);
    assert(first.Until("\"step\":\"capture\""));
    Child second(self, at, recomp);
    assert(second.Until("\"step\":\"capture\""));
    ::kill(second.pid, SIGTERM);  // Pause where the player is looking stops the one that works
    assert(second.End() == 2 && first.End() == 2);

    Child third(self, at, recomp);
    assert(third.Until("\"step\":\"capture\""));
    Child fourth(self, at, recomp);
    assert(fourth.Until("\"step\":\"capture\""));
    ::kill(third.pid, SIGKILL);  // the one that worked dies: the other goes on
    assert(third.End() == -SIGKILL && fourth.End() == 0);
}

void Memory() {
    uint64_t free_now = 3ull << 30;
    JobGate::Options o;
    o.max_jobs = 4;
    o.margin = 1ull << 30;
    o.base = 0;
    o.per_byte = 1.0;
    o.retry = std::chrono::milliseconds(5);
    o.available = [&] { return free_now; };
    {
        JobGate gate(o);
        const uint64_t gb = 1ull << 30;
        const uint64_t a = gate.Enter(gb), b = gate.Enter(gb);  // 3 >= 1 + 0.5 + 1
        assert(gate.Peak() == 2 && gate.Waits() == 0);
        std::atomic<bool> in{false};
        std::thread third([&] { const uint64_t c = gate.Enter(gb * 3 / 2); in = true; gate.Leave(c, gb, 0); });
        Nap(40);
        assert(!in);  // 1.5 + 1 + 1 do not fit in 3
        gate.Leave(a, gb, 0);
        third.join();
        assert(in && gate.Waits() == 1);
        gate.Leave(b, gb, 2 * gb);
        assert(gate.Need(gb) == 2 * gb);  // learned from the job that ended
    }
    free_now = 0;  // a full Mac: one at a time, never none
    JobGate gate(o);
    gate.Leave(gate.Enter(1), 1, 0);
    assert(gate.Peak() == 1 && AvailableMemory() > 0);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--helper") return Helper(Places(argv[2]), argv[3]);
    assert(argc == 2);
    Memory();
    if (!prepare::DetectToolchain().available) return std::puts("[test_step_list] no compiler: only the memory gate was tested"), 0;
    const std::string self = fs::absolute(argv[0]).string(), recomp = fs::absolute(argv[1]).string();
    const fs::path tmp = fs::temp_directory_path() / ("macky_step_list_" + std::to_string(::getpid()));
    std::thread paused([&] { StoppedInEveryStep(self, tmp / "paused", recomp, SIGTERM); });
    std::thread killed([&] { StoppedInEveryStep(self, tmp / "killed", recomp, SIGKILL); });
    TwoAtOnce(self, tmp / "two", recomp);
    paused.join();
    killed.join();
    fs::remove_all(tmp);
    std::puts("[test_step_list] OK");
    return 0;
}
