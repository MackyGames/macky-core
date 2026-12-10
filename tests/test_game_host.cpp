// Game host glue (game_launch.hpp, x86_game_host.hpp): pure parts, no window and no game.
#include "macky/game_launch.hpp"
#include "macky/x86_game_host.hpp"

#include <SDL2/SDL.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;
using namespace macky::game;

static std::string ReadAll(const std::string& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static void TestLaunchConfig(const fs::path& dir) {
    const std::string cfg = (dir / "launch.cfg").string();
    {
        std::ofstream out(cfg);
        out << "# comment\n\n  exe = ~/Games/Game.exe \nnative_module=/x/m.dylib\ndev_console=yes\ncoverage=1\n"
               "cache_url=https://c.example\npantalla_completa=0\ngame_language=es\nno_equals_sign\n";
    }
    const LaunchConfig c = ReadLaunchConfig(cfg, "/Users/u");
    assert(c.exe == "/Users/u/Games/Game.exe");
    assert(c.native_module == "/x/m.dylib");
    assert(c.dev_console && c.coverage);
    assert(c.cache_url == "https://c.example" && c.semilla_url.empty());
    assert(c.pantalla_completa == 0);
    assert(c.extra.size() == 1 && c.extra.at("game_language") == "es");

    const LaunchConfig none = ReadLaunchConfig((dir / "missing.cfg").string(), "/Users/u");
    assert(none.exe.empty() && !none.dev_console && none.pantalla_completa == -1 && none.extra.empty());
    assert(StateDir("/Users/u", "TheSims2") == "/Users/u/Library/Application Support/MackyGames/TheSims2");
    std::puts("launch.cfg OK");
}

static void TestLaunchArgs(const fs::path& dir) {
    const std::string cfg = (dir / "args.cfg").string();
    {
        std::ofstream out(cfg);
        out << "exe=/cfg/Game.exe\nnative_module=/cfg/m.dylib\nmy_key=1\n";
    }
    const char* argv[] = {"game", "--smoke-test", "--exe", "/cli/Game.exe", "--max-steps", "500", "--skip-intro",
                          "--no-prepare", "--level", "3"};
    const LaunchConfig c = ReadLaunch(cfg, "/Users/u", 10, argv);
    assert(c.exe == "/cli/Game.exe" && c.native_module == "/cfg/m.dylib");
    assert(c.max_steps == 500 && c.no_prepare && !c.no_native_module);
    assert(c.extra.at("my_key") == "1");
    assert((c.unknown_args == std::vector<std::string>{"--smoke-test", "--skip-intro", "--level", "3"}));

    // --native-module none (or --no-native-module) also drops native_module= of launch.cfg.
    const char* none[] = {"game", "--native-module", "none"};
    const LaunchConfig n = ReadLaunch(cfg, "/Users/u", 3, none);
    assert(n.no_native_module && n.native_module.empty() && n.unknown_args.empty());
    LaunchConfig m = ReadLaunchConfig(cfg, "/Users/u");
    const char* off[] = {"game", "--no-native-module", "--exe"}; // a flag missing its value is passed through
    ApplyLaunchArgs(m, 3, off);
    assert(m.no_native_module && m.native_module.empty() && m.exe == "/cfg/Game.exe");
    assert((m.unknown_args == std::vector<std::string>{"--exe"}));
    std::puts("launch args OK");
}

static void TestPerExeName() {
    const std::string sha = "94ca5098cc5d715d883304e6850d4ab043c47cc4c142dbfa85f82edb37d44cb0";
    assert(PerExeName("sims2_native", ".dylib", sha) == "sims2_native-94ca5098cc5d715d.dylib");
    assert(PerExeName("coverage", "", sha) == "coverage-94ca5098cc5d715d");
    assert(PerExeName("coverage", "", "") == "coverage");
    std::puts("per-exe names OK");
}

static void TestWriteFileAtomic(const fs::path& dir) {
    const std::string p = (dir / "state.json").string();
    assert(WriteFileAtomic(p, "uno"));
    assert(ReadAll(p) == "uno" && !fs::exists(p + ".bak") && !fs::exists(p + ".tmp"));
    assert(WriteFileAtomic(p, "dos"));
    assert(ReadAll(p) == "dos" && ReadAll(p + ".bak") == "uno" && !fs::exists(p + ".tmp"));
    assert(!WriteFileAtomic((dir / "no" / "such" / "folder").string(), "x"));
    std::puts("atomic write OK");
}

static void TestMouseKeyFlags() {
    // SDL_GetModState() is 0 without a window, so only the buttons count here.
    assert(MouseKeyFlags(SDL_BUTTON_LMASK, false) == 0x0001u);
    assert(MouseKeyFlags(SDL_BUTTON_LMASK, true) == 0x0002u); // Ctrl+click stands in for the right button
    assert(MouseKeyFlags(SDL_BUTTON_RMASK | SDL_BUTTON_MMASK, false) == (0x0002u | 0x0010u));
    assert(MouseKeyFlags(0, false) == 0u);
    std::puts("mouse key flags OK");
}

int main() {
    const fs::path dir = fs::temp_directory_path() / ("macky_game_host_" + std::to_string(getpid()));
    fs::create_directories(dir);
    TestLaunchConfig(dir);
    TestLaunchArgs(dir);
    TestPerExeName();
    TestWriteFileAtomic(dir);
    TestMouseKeyFlags();
    fs::remove_all(dir);
    std::puts("game_host OK");
    return 0;
}
