// What every launcher's helper shares (macky/launcher_helper.hpp): the texts it hands over and the programs it runs.
#include "macky/launcher_helper.hpp"

#include <signal.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

namespace fs = std::filesystem;
using namespace macky;

static std::string Read(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), {});
}

int main() {
    const std::string dir = (fs::temp_directory_path() / ("macky_helper_" + std::to_string(::getpid()))).string();
    fs::create_directories(dir + "/core"), fs::create_directories(dir + "/game");
    const auto write = [&](const std::string& f, const std::string& t) { std::ofstream(dir + "/" + f) << t; };

    // The language's text wins, English fills what it does not have, and other prefixes stay out.
    write("core/en.strings", "macky.launcher.pause = Pause\nmacky.launcher.retry = Try again\nmacky.menu.help = Help\n");
    write("core/es.strings", "macky.launcher.pause = Pausar\n");
    write("game/en.strings", "aom.launcher.name = Age\n");
    {
        std::FILE* f = std::fopen((dir + "/texts").c_str(), "w");
        steps::Writer out(f);
        assert(helper::Texts(out, {{dir + "/core", dir + "/game"}, {"macky.launcher.", "aom.launcher."}, "es", {"en", "es"}}) == 0);
        std::fclose(f);
        const std::string t = Read(dir + "/texts");
        assert(t.find("\"macky.launcher.pause\",\"value\":\"Pausar\"") != std::string::npos);
        assert(t.find("\"macky.launcher.retry\",\"value\":\"Try again\"") != std::string::npos);
        assert(t.find("\"aom.launcher.name\",\"value\":\"Age\"") != std::string::npos);
        assert(t.find("macky.menu") == std::string::npos);
        assert(t.find("\"code\":\"es\"") != std::string::npos);
    }

    // What the launcher remembers: one value never loses another, and a line break never makes a new one.
    assert(helper::Value(dir + "/state", "root").empty());
    assert(helper::SetValue(dir + "/state", "root", "/a b/c=d") && helper::SetValue(dir + "/state", "setup", "1\nlog=0"));
    assert(helper::Value(dir + "/state", "root") == "/a b/c=d" && helper::Value(dir + "/state", "setup") == "1" && helper::Value(dir + "/state", "log").empty());

    // A report before the first start: only the log, without what may be a sign-in.
    {
        write("game.log", "open https://login.example.com/a?code=SECRET\n");
        diag::Options o;
        o.app_name = "Test";
        o.log_path = dir + "/game.log";
        std::FILE* f = std::fopen((dir + "/lines").c_str(), "w");
        steps::Writer out(f);
        assert(helper::Report(out, o, dir + "/report.zip") == 0);
        std::fclose(f);
        assert(helper::RunProgram({"/usr/bin/ditto", "-x", "-k", dir + "/report.zip", dir + "/report"}, {}, "") == 0);
        assert(Read(dir + "/report/log.txt") == "open https://login.example.com/a?<removed>\n");
        assert(Read(dir + "/report/info.txt").find("app=Test\n") == 0);
    }

    // A program: its environment, its output, its exit status.
    const std::string log = dir + "/log";
    ::setenv("MACKY_TEST_X", "old", 1);
    assert(helper::RunProgram({"/bin/sh", "-c", "echo $MACKY_TEST_X; exit 3"}, {"MACKY_TEST_X=new"}, log) == 3);
    assert(Read(log) == "new\n");
    assert(helper::RunProgram({"/does/not/exist"}, {}, log) == -1);

    // Pause ends the program and what it started.
    steps::InstallStopSignals();
    std::thread pause([] { std::this_thread::sleep_for(std::chrono::milliseconds(500)); ::kill(::getpid(), SIGTERM); });
    const auto t0 = std::chrono::steady_clock::now();
    int looks = 0;
    assert(helper::RunProgram({"/bin/sh", "-c", "sleep 30 & echo $! > " + dir + "/child; wait"}, {}, log, [&] { ++looks; }) == -1);
    pause.join();
    assert(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5) && looks > 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    assert(::kill(std::stoi(Read(dir + "/child")), 0) != 0);

    fs::remove_all(dir);
    std::printf("launcher_helper: ok\n");
}
