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
        out << "# comentario\n\n  exe = ~/Juegos/Game.exe \nnative_module=/x/m.dylib\ndev_console=yes\ncoverage=1\n"
               "cache_url=https://c.example\npantalla_completa=0\nidioma_juego=es\nsin_igual\n";
    }
    const LaunchConfig c = ReadLaunchConfig(cfg, "/Users/u");
    assert(c.exe == "/Users/u/Juegos/Game.exe");
    assert(c.native_module == "/x/m.dylib");
    assert(c.dev_console && c.coverage);
    assert(c.cache_url == "https://c.example" && c.semilla_url.empty());
    assert(c.pantalla_completa == 0);
    assert(c.extra.size() == 1 && c.extra.at("idioma_juego") == "es");

    const LaunchConfig none = ReadLaunchConfig((dir / "no_existe.cfg").string(), "/Users/u");
    assert(none.exe.empty() && !none.dev_console && none.pantalla_completa == -1 && none.extra.empty());
    assert(StateDir("/Users/u", "TheSims2") == "/Users/u/Library/Application Support/MackyGames/TheSims2");
    std::puts("launch.cfg OK");
}

static void TestPerExeName() {
    const std::string sha = "94ca5098cc5d715d883304e6850d4ab043c47cc4c142dbfa85f82edb37d44cb0";
    assert(PerExeName("sims2_native", ".dylib", sha) == "sims2_native-94ca5098cc5d715d.dylib");
    assert(PerExeName("coverage", "", sha) == "coverage-94ca5098cc5d715d");
    assert(PerExeName("coverage", "", "") == "coverage");
    std::puts("per-exe names OK");
}

static void TestWriteFileAtomic(const fs::path& dir) {
    const std::string p = (dir / "estado.json").string();
    assert(WriteFileAtomic(p, "uno"));
    assert(ReadAll(p) == "uno" && !fs::exists(p + ".bak") && !fs::exists(p + ".tmp"));
    assert(WriteFileAtomic(p, "dos"));
    assert(ReadAll(p) == "dos" && ReadAll(p + ".bak") == "uno" && !fs::exists(p + ".tmp"));
    assert(!WriteFileAtomic((dir / "no" / "hay" / "carpeta").string(), "x"));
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
    TestPerExeName();
    TestWriteFileAtomic(dir);
    TestMouseKeyFlags();
    fs::remove_all(dir);
    std::puts("game_host OK");
    return 0;
}
