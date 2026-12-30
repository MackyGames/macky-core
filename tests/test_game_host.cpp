// Game host glue (game_launch.hpp, x86_game_host.hpp): pure parts, no window and no game.
#include "macky/game_launch.hpp"
#include "macky/x64_game_host.hpp"
#include "macky/x86_game_host.hpp"
#include "macky/x86_hybrid.hpp"

#include <SDL2/SDL.h>
#include <unistd.h>

#include <cassert>
#include <cmath>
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

static void TestRetinaMapping() {
    // AoM on a 3024 x 1964 pixel panel at 2 pixels per point: the guest's full-screen client is a 1512 x 982
    // point window; point (972.5, 576) is the guest pixel (1945, 1152) (the Welcome screen's Continue button).
    assert(PixelsToPoints(3024, 2.0f) == 1512 && PixelsToPoints(1964, 2.0f) == 982);
    assert(PixelsToPoints(853, 2.0f) == 427 && PixelsToPoints(0, 2.0f) == 1 && PixelsToPoints(640, 0.0f) == 640);
    int cw = 0, ch = 0;
    ClientPixels(1800, 1130, 3600, 2260, 1800, 3024, &cw, &ch); // scaled desktop, full screen
    assert(cw == 3024 && ch == 1898);
    ClientPixels(1512, 982, 3024, 1964, 1512, 3024, &cw, &ch); // the panel's own 2x desktop
    assert(cw == 3024 && ch == 1964);
    ClientPixels(800, 600, 800, 600, 1920, 3840, &cw, &ch); // never above the drawable
    assert(cw == 800 && ch == 600);
    ClientPixels(1800, 1130, 3600, 2260, 1800, 0, &cw, &ch); // unknown panel
    assert(cw == 3600 && ch == 2260);
    GamePoint p = WindowToClient(972.5f, 576.0f, 1512, 982, 3024, 1964);
    assert(p.inside && p.x == 1945 && p.y == 1152);
    p = WindowToClient(0.0f, 0.0f, 1512, 982, 3024, 1964);
    assert(p.inside && p.x == 0 && p.y == 0);
    p = WindowToClient(1511.9f, 981.9f, 1512, 982, 3024, 1964);
    assert(p.inside && p.x == 3023 && p.y == 1963);
    // Full screen on a scaled desktop, with the game drawing at the panel's 3024 x 1964: fitted to 1800 x 1130 points.
    p = WindowToClient(900.0f, 565.0f, 1800, 1130, 3024, 1964);
    assert(p.inside && p.x == 1512 && p.y == 982);
    // Outside (title bar drag, past the edge): clamped, not inside.
    p = WindowToClient(-3.0f, 2000.0f, 1512, 982, 3024, 1964);
    assert(!p.inside && p.x == 0 && p.y == 1963);
    // A window macOS clamped to a different size still maps by the real sizes of both.
    p = WindowToClient(500.0f, 300.0f, 1000, 600, 3024, 1964);
    assert(p.x == 1512 && p.y == 982);
    assert(!WindowToClient(1, 1, 0, 0, 3024, 1964).inside);
    float wx = 0, wy = 0;
    assert(ClientToWindow(1945, 1152, 1512, 982, 3024, 1964, &wx, &wy));
    p = WindowToClient(wx, wy, 1512, 982, 3024, 1964);
    assert(p.x == 1945 && p.y == 1152);
    assert(!ClientToWindow(1, 1, 1512, 982, 0, 0, &wx, &wy));
    // A window zoomed to another shape (1800 x 1008 pt): the image is 1552 pt wide between two bars, so the point is
    // measured on it. Stretched over the window this click landed 174 px to the left (AoM, 2026-12-24).
    p = WindowToClient(1546.0f, 827.0f, 1800, 1008, 3024, 1964);
    assert(p.inside && p.x >= 2770 && p.x <= 2772 && p.y == 1611);
    p = WindowToClient(900.0f, 504.0f, 1800, 1008, 3024, 1964);
    assert(p.inside && p.x == 1512 && p.y == 982);
    p = WindowToClient(60.0f, 504.0f, 1800, 1008, 3024, 1964);   // on the left bar
    assert(!p.inside && p.x == 0 && p.y == 982);
    p = WindowToClient(500.0f, 20.0f, 1000, 1000, 3024, 1964);   // bars above and below
    assert(!p.inside && p.y == 0);
    assert(ClientToWindow(2771, 1611, 1800, 1008, 3024, 1964, &wx, &wy));
    assert(std::fabs(wx - 1546.0f) < 0.6f && std::fabs(wy - 827.0f) < 0.6f);
    std::puts("retina mapping OK");
}

// Records what GuestInput posts (the 64-bit host's X64Guest posts the same to HostInput).
struct RecordingGuest final : Guest {
    struct Msg { uint32_t m, wp, lp; };
    std::vector<Msg> msgs;
    void PostWindowMessage(uint32_t m, uint32_t wp, uint32_t lp) override { msgs.push_back({m, wp, lp}); }
    uint64_t MessagePumpCount() const override { return 0; }
    void RequestStop() override {}
    void SetKeyToggle(uint32_t, bool) override {}
};

static void TestScriptClickTakesTheMousePath() {
    // The script's click is pushed into SDL's queue and read back by the same loop as the physical mouse:
    // SDL event -> GuestInput (window points -> client pixels) -> WM_MOUSEMOVE / WM_LBUTTONDOWN / WM_LBUTTONUP.
    assert(SDL_Init(SDL_INIT_EVENTS) == 0);
    while (SDL_PollEvent(nullptr)) SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    constexpr int kWinW = 1512, kWinH = 982, kCw = 3024, kCh = 1964;
    auto to_host = [](int cx, int cy, uint32_t* id, float* wx, float* wy) {
        *id = 7;
        return ClientToWindow(cx, cy, kWinW, kWinH, kCw, kCh, wx, wy);
    };
    auto click = SdlClickHook(to_host);
    assert(click(1945, 1152, 0));
    assert(!SdlClickHook([](int, int, uint32_t*, float*, float*) { return false; })(1, 1, 0)); // no window yet
    GuestInput in;
    RecordingGuest g;
    const PointMapper map = [](float x, float y) { return WindowToClient(x, y, kWinW, kWinH, kCw, kCh); };
    SDL_Event e;
    int n = 0;
    while (SDL_PollEvent(&e)) {
        assert(e.type != SDL_MOUSEMOTION || e.motion.windowID == 7);
        if (in.OnEvent(e, g, map)) ++n;
    }
    assert(n == 3 && g.msgs.size() == 3);
    // One pixel of rounding at 2 pixels per point (SDL2 mouse events carry whole points).
    const uint32_t lp = g.msgs[0].lp;
    const uint32_t x = lp & 0xFFFF, y = lp >> 16;
    assert(x >= 1944 && x <= 1945 && y >= 1152 && y <= 1153);
    assert(g.msgs[0].m == 0x0200 && g.msgs[1].m == 0x0201 && g.msgs[2].m == 0x0202);
    assert(g.msgs[1].wp == 0x0001 && g.msgs[1].lp == lp && g.msgs[2].wp == 0 && g.msgs[2].lp == lp);
    SDL_Quit();
    std::puts("script click via SDL OK");
}

static void TestScriptKeyChordViaSdl() {
    assert(SDL_Init(SDL_INIT_EVENTS) == 0);
    while (SDL_PollEvent(nullptr)) SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);
    auto key = macky::guion::SdlKeyHook();
    assert(!key(""));
    assert(!key("Ctrl+NotAKey"));
    assert(key("Ctrl+Shift+C"));
    struct Ev { uint32_t type; SDL_Scancode sc; uint8_t state; };
    std::vector<Ev> got;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP)
            got.push_back({e.type, e.key.keysym.scancode, e.key.state});
    }
    assert(got.size() == 6);
    // Down in order: LCTRL, LSHIFT, C; up in reverse order: C, LSHIFT, LCTRL.
    assert(got[0].type == SDL_KEYDOWN && got[0].sc == SDL_SCANCODE_LCTRL && got[0].state == SDL_PRESSED);
    assert(got[1].type == SDL_KEYDOWN && got[1].sc == SDL_SCANCODE_LSHIFT && got[1].state == SDL_PRESSED);
    assert(got[2].type == SDL_KEYDOWN && got[2].sc == SDL_SCANCODE_C && got[2].state == SDL_PRESSED);
    assert(got[3].type == SDL_KEYUP && got[3].sc == SDL_SCANCODE_C && got[3].state == SDL_RELEASED);
    assert(got[4].type == SDL_KEYUP && got[4].sc == SDL_SCANCODE_LSHIFT && got[4].state == SDL_RELEASED);
    assert(got[5].type == SDL_KEYUP && got[5].sc == SDL_SCANCODE_LCTRL && got[5].state == SDL_RELEASED);

    // Single key name containing '+' still resolves directly.
    assert(key("Keypad +"));
    got.clear();
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP)
            got.push_back({e.type, e.key.keysym.scancode, e.key.state});
    }
    assert(got.size() == 2 && got[0].type == SDL_KEYDOWN && got[0].sc == SDL_SCANCODE_KP_PLUS &&
           got[1].type == SDL_KEYUP && got[1].sc == SDL_SCANCODE_KP_PLUS);
    SDL_Quit();
    std::puts("script key chord via SDL OK");
}

static void TestX86GuionTextPostsWmChar() {
    // PostText converts UTF-8 to cp1252 WM_CHAR directly without pushing SDL_TEXTINPUT (which segfaults in
    // sdl2-compat 2.32.76).
    RecordingGuest rg;
    PostText(rg, "A\xC3\xB1"); // "Añ" -> 'A' (0x41), 'ñ' (0xF1)
    assert(rg.msgs.size() == 2);
    assert(rg.msgs[0].m == macky::win32kbd::WM_CHAR && rg.msgs[0].wp == 'A' && rg.msgs[0].lp == 1u);
    assert(rg.msgs[1].m == macky::win32kbd::WM_CHAR && rg.msgs[1].wp == 0xF1u && rg.msgs[1].lp == 1u);

    assert(SDL_Init(SDL_INIT_EVENTS) == 0);
    while (SDL_PollEvent(nullptr)) SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);

    macky::X86HybridExecutor* active = nullptr;
    auto hooks = X86GuionHooks([&]() { return active; }, [] {});
    assert(!hooks.text("hello")); // no executor yet

    macky::X86HybridExecutor ex;
    active = &ex;
    assert(hooks.text("hi\t!\xC3\xB1")); // tab (< 0x20) is dropped by Utf8ToCp1252Chars

    // Confirm no SDL_TEXTINPUT was pushed to SDL's queue.
    SDL_Event e;
    while (SDL_PollEvent(&e)) assert(e.type != SDL_TEXTINPUT);

    std::vector<macky::X86HybridExecutor::HostWindowEvent> ev;
    ex.DrainHostWindowEvents(ev);
    const std::vector<uint32_t> expected = {'h', 'i', '!', 0xF1u};
    assert(ev.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        assert(ev[i].message == macky::win32kbd::WM_CHAR);
        assert(ev[i].wparam == expected[i]);
        assert(ev[i].lparam == 1u);
    }
    SDL_Quit();
    std::puts("x86 guion text -> WM_CHAR OK");
}

int main() {
    const fs::path dir = fs::temp_directory_path() / ("macky_game_host_" + std::to_string(getpid()));
    fs::create_directories(dir);
    TestLaunchConfig(dir);
    TestLaunchArgs(dir);
    TestPerExeName();
    TestWriteFileAtomic(dir);
    TestMouseKeyFlags();
    TestRetinaMapping();
    TestScriptClickTakesTheMousePath();
    TestScriptKeyChordViaSdl();
    TestX86GuionTextPostsWmChar();
    fs::remove_all(dir);
    std::puts("game_host OK");
    return 0;
}
