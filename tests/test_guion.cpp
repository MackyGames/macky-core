// In-game test scripts (macky/guion.hpp): parser, step machine, limits, log lines, capture PNG and the
// executor's one-shot frame capture, all with fake clocks and hooks (no game, no window).
#include "macky/guion.hpp"
#include "macky/x86_hybrid.hpp"

#include <SDL2/SDL.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace macky::guion;

namespace {

struct Fake {
    double wall = 0, game = 0;
    uint64_t frames = 0, draws = 0;
    std::vector<std::string> log;
    std::vector<std::string> input;  // "clic 0 10 20", "tecla Escape", "texto hola"
    int quits = 0;
    bool input_ready = true;
    FrameCallback pending_frame;
    std::map<std::string, int> states;

    Hooks MakeHooks() {
        Hooks h;
        h.wall_seconds = [this] { return wall; };
        h.game_seconds = [this] { return game; };
        h.drawn_frames = [this] { return frames; };
        h.last_frame_draws = [this] { return draws; };
        h.click = [this](int x, int y, int b) {
            if (!input_ready) return false;
            input.push_back("clic " + std::to_string(b) + " " + std::to_string(x) + " " + std::to_string(y));
            return true;
        };
        h.key = [this](const std::string& k) {
            if (k == "Desconocida") return false;
            input.push_back("tecla " + k);
            return true;
        };
        h.text = [this](const std::string& t) { input.push_back("texto " + t); return true; };
        h.state = [this](const std::string& n) {
            auto it = states.find(n);
            return it == states.end() ? -1 : it->second;
        };
        h.request_frame = [this](FrameCallback cb) { pending_frame = std::move(cb); return true; };
        h.quit = [this] { ++quits; };
        h.log = [this](const std::string& l) { log.push_back(l); };
        return h;
    }
    bool Logged(const std::string& needle) const {
        for (const auto& l : log)
            if (l.find(needle) != std::string::npos) return true;
        return false;
    }
};

std::vector<Step> MustParse(const std::string& text, const std::vector<std::string>& extra = {}) {
    ParseResult r = Parse(text, extra);
    if (!r.ok()) std::fprintf(stderr, "parse error line %d: %s\n", r.error_line, r.error.c_str());
    assert(r.ok());
    return r.steps;
}

void TestParse() {
    auto s = MustParse("# comment\n\nesperar 5s\nesperar 120 cuadros  # end of line\nesperar_log \"Present #2\" 30s\n"
                       "clic 10 20\nclic_derecho 1 2\ntecla Escape\nescribir \"hola \\\"mundo\\\"\"\ncaptura a/b.png\n"
                       "esperar_draws 1000 60s\nesperar_estado barrio\ntope 30s\nsalir\n");
    assert(s.size() == 12);
    assert(s[0].command == "esperar" && s[0].args[0] == "5s" && s[0].line == 3);
    assert(s[2].args[0] == "Present #2" && s[2].args[1] == "30s");
    assert(s[6].args[0] == "hola \"mundo\"");
    assert(s[6].Text() == "escribir \"hola \\\"mundo\\\"\"");
    double d = 0;
    assert(ParseSeconds("500ms", &d) && d == 0.5);
    assert(ParseSeconds("2.5", &d) && d == 2.5);
    assert(!ParseSeconds("abc", &d) && !ParseSeconds("-1s", &d));

    const char* bad[] = {"volar 1 2", "esperar", "esperar 5 minutos", "clic 10", "clic -1 2", "tecla", "esperar_draws 0",
                         "esperar_log \"sin cerrar", "captura", "tope 0s", "salir ya", "esperar_log x nunca"};
    for (const char* b : bad) {
        ParseResult r = Parse(std::string("esperar 1s\n") + b + "\n");
        assert(!r.ok() && r.error_line == 2 && r.steps.empty());
    }
    assert(Parse("abrir_barrio Pleasantview\n", {"abrir_barrio"}).ok());
}

void TestHappyPath() {
    Fake f;
    auto steps = MustParse("esperar 5s\nclic 100 200\ntecla Escape\nescribir hola\nesperar 3 cuadros\n"
                           "esperar_draws 500 20s\nesperar_estado listo\nsalir\n");
    Runner r("t", steps, f.MakeHooks());
    assert(f.Logged("MACKY_GUION inicio 8 pasos (t)"));
    r.Tick();
    assert(!r.Finished() && r.CurrentStep() == 0 && f.Logged("MACKY_GUION paso 1 va esperar 5s"));
    f.game = 4.9; r.Tick();
    assert(r.CurrentStep() == 0);
    f.game = 5.0; r.Tick();  // esperar done, then clic, tecla, escribir in the same Tick; stops at "3 cuadros"
    assert(f.Logged("MACKY_GUION paso 1 ok game clock"));
    assert(f.input.size() == 3 && f.input[0] == "clic 0 100 200" && f.input[1] == "tecla Escape" && f.input[2] == "texto hola");
    assert(r.CurrentStep() == 4);
    f.frames = 2; r.Tick();
    assert(r.CurrentStep() == 4);
    f.frames = 3; r.Tick();
    assert(r.CurrentStep() == 5);
    f.draws = 499; r.Tick();
    assert(r.CurrentStep() == 5);
    f.draws = 1400; f.states["listo"] = 0; r.Tick();
    assert(f.Logged("MACKY_GUION paso 6 ok 1400 draws") && r.CurrentStep() == 6);
    f.states["listo"] = 1; r.Tick();
    assert(r.Finished() && !r.Failed());
    assert(f.Logged("MACKY_GUION paso 8 ok") && f.Logged("MACKY_GUION fin ok 8 pasos"));
    assert(f.quits == 1);
    // "fin" comes before quit is asked, so `macky run --until "MACKY_GUION fin"` sees it while the game exits.
    assert(f.log.back().find("MACKY_GUION fin ok") == 0);
    r.Tick();
    assert(f.quits == 1);
}

void TestTimeouts() {
    {   // esperar_log: only lines after the step started, own lines ignored, wall-clock limit
        Fake f;
        Runner r("t", MustParse("esperar_log \"Present #5\" 10s\n"), f.MakeHooks());
        r.FeedLogLine("[x86 D3D9 Present #5] before");  // before the step started: not seen
        r.Tick();
        r.FeedLogLine("MACKY_GUION paso 9 va esperar_log \"Present #5\"");
        f.wall = 5; r.Tick();
        assert(!r.Finished());
        r.FeedLogLine("[x86 D3D9 Present #5] draws=8");
        r.Tick();
        assert(r.Finished() && !r.Failed() && f.Logged("ok line: [x86 D3D9 Present #5] draws=8"));
        assert(f.quits == 0);  // no 'salir': the game keeps running
    }
    {
        Fake f;
        Runner r("t", MustParse("esperar_log nunca 10s\nsalir\n"), f.MakeHooks());
        r.Tick();
        f.wall = 9.9; r.Tick();
        assert(!r.Finished());
        f.wall = 10; r.Tick();
        assert(r.Failed() && f.Logged("MACKY_GUION paso 1 fallo not seen: nunca in 10 s"));
        assert(f.Logged("MACKY_GUION fin fallo paso 1") && f.quits == 1);
        assert(!f.Logged("paso 2"));
    }
    {   // tope changes the default limit; input not ready yet retries until it is
        Fake f;
        f.input_ready = false;
        Runner r("t", MustParse("tope 3s\nclic 1 2\nclic 3 4\n"), f.MakeHooks());
        r.Tick();
        f.wall = 2; r.Tick();
        assert(r.CurrentStep() == 1);
        f.input_ready = true; r.Tick();
        assert(r.CurrentStep() == 2 || r.Finished());
        assert(f.input.size() == 2);
        f.input_ready = false;
    }
    {
        Fake f;
        f.input_ready = false;
        Runner r("t", MustParse("tope 3s\nclic 1 2\n"), f.MakeHooks());
        r.Tick();
        f.wall = 3; r.Tick();
        assert(r.Failed() && f.Logged("could not be delivered in 3 s"));
    }
    {   // unknown state fails at once; an unknown key fails at the limit
        Fake f;
        Runner r("t", MustParse("esperar_estado nada\n"), f.MakeHooks());
        r.Tick();
        assert(r.Failed() && f.Logged("unknown state: nada"));
        Fake g;
        Runner r2("t", MustParse("tope 1s\ntecla Desconocida\n"), g.MakeHooks());
        r2.Tick();
        assert(!r2.Finished());
        g.wall = 1; r2.Tick();
        assert(r2.Failed() && g.Logged("Desconocida could not be delivered in 1 s"));
    }
    {   // a game command with Pending, then Ok
        Fake f;
        Hooks h = f.MakeHooks();
        int calls = 0;
        h.commands["abrir_barrio"] = [&](const std::vector<std::string>& a, double) {
            ++calls;
            return calls < 3 ? CommandResult::Pending() : CommandResult::Ok("opened " + a[0]);
        };
        Runner r("t", MustParse("abrir_barrio Pleasantview\n", {"abrir_barrio"}), std::move(h));
        r.Tick(); r.Tick();
        assert(!r.Finished());
        r.Tick();
        assert(r.Finished() && !r.Failed() && f.Logged("paso 1 ok opened Pleasantview"));
    }
    {   // missing hooks fail with a clear reason instead of hanging
        Hooks h;
        std::vector<std::string> log;
        h.log = [&](const std::string& l) { log.push_back(l); };
        Runner r("t", MustParse("esperar 2 cuadros\n"), std::move(h));
        r.Tick();
        assert(r.Failed());
        bool seen = false;
        for (auto& l : log) seen = seen || l.find("Hooks::drawn_frames") != std::string::npos;
        assert(seen);
    }
}

void TestCapture() {
    const std::string dir = std::filesystem::temp_directory_path().string() + "/macky_test_guion_" + std::to_string(getpid());
    setenv("MACKY_GUION_SALIDA", dir.c_str(), 1);
    {
        Fake f;
        Runner r("t", MustParse("captura sub/cuadro.png 5s\n"), f.MakeHooks());
        r.Tick();
        assert(f.pending_frame && !r.Finished());
        std::vector<uint32_t> px(4 * 2, 0xFF000000u);
        px[0] = 0xFFFFFFFFu;
        px[1] = 0xFF102030u;
        std::thread t([&] { f.pending_frame(4, 2, px.data()); });  // the game thread hands the frame over
        t.join();
        r.Tick();
        assert(r.Finished() && !r.Failed());
        assert(f.Logged(dir + "/sub/cuadro.png 4x2 non-black 25%"));
        std::ifstream png(dir + "/sub/cuadro.png", std::ios::binary);
        char sig[8] = {};
        png.read(sig, 8);
        assert(png && static_cast<unsigned char>(sig[0]) == 0x89 && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G');
    }
    {
        Fake f;
        Runner r("t", MustParse("captura x.png 2s\n"), f.MakeHooks());
        r.Tick();
        f.wall = 2; r.Tick();
        assert(r.Failed() && f.Logged("no frame drawn in 2 s"));
        // A frame that arrives after the runner is gone is dropped, not written to freed memory.
        auto cb = f.pending_frame;
        { Runner gone("t", MustParse("captura y.png\n"), f.MakeHooks()); gone.Tick(); cb = f.pending_frame; }
        uint32_t one = 0xFFFFFFFFu;
        cb(1, 1, &one);
    }
    std::filesystem::remove_all(dir);
    unsetenv("MACKY_GUION_SALIDA");
    assert(NonBlackFraction(0, 0, nullptr) == 0.0);
}

void TestExecutorOneShot() {
    // The executor side the D3D9 bridge drives: one request, one delivery, then nothing pending.
    macky::X86HybridExecutor ex;
    assert(!ex.FrameCapturePending());
    int got = 0;
    ex.RequestFrameCapture([&](uint32_t w, uint32_t h, const uint32_t* p) { got += (w == 2 && h == 1 && p[1] == 7u) ? 1 : 100; });
    assert(ex.FrameCapturePending());
    const uint32_t px[2] = {0u, 7u};
    ex.DeliverFrameCapture(2, 1, px);
    assert(got == 1 && !ex.FrameCapturePending());
    ex.DeliverFrameCapture(2, 1, px);  // no request: nothing happens
    assert(got == 1);
    ex.NotePresent(10, 20, true, 1234);
    auto c = ex.PresentCountersNow();
    assert(c.last_draws == 1234 && c.drawn_presents == 1 && c.width == 10);
    ex.NotePresent(10, 20, false);
    assert(ex.PresentCountersNow().last_draws == 0);
}

void TestFromEnv() {
    const std::string path = std::filesystem::temp_directory_path().string() + "/macky_test_guion_" + std::to_string(getpid()) + ".txt";
    unsetenv("MACKY_GUION");
    Fake f;
    assert(FromEnv(f.MakeHooks(), false) == nullptr && f.log.empty());
    { std::ofstream(path) << "esperar 1s\nvolar\n"; }
    setenv("MACKY_GUION", path.c_str(), 1);
    assert(FromEnv(f.MakeHooks(), false) == nullptr);
    assert(f.Logged("line 2: unknown command: volar") && f.Logged("MACKY_GUION fin fallo paso 0") && f.quits == 1);
    { std::ofstream(path) << "esperar 1s\n"; }
    Fake g;
    auto r = FromEnv(g.MakeHooks(), false);
    assert(r && g.Logged("MACKY_GUION inicio 1 pasos"));
    unsetenv("MACKY_GUION");
    std::filesystem::remove(path);
}

void TestResolveSdlKeyChord() {
    std::vector<int> sc;
    // Single keys, including SDL key names that contain '+'.
    assert(ResolveSdlKeyChord("Escape", sc) && sc == std::vector<int>{SDL_SCANCODE_ESCAPE});
    assert(ResolveSdlKeyChord("Keypad +", sc) && sc == std::vector<int>{SDL_SCANCODE_KP_PLUS});
    assert(ResolveSdlKeyChord("A", sc) && sc == std::vector<int>{SDL_SCANCODE_A});

    // Standalone modifier aliases.
    assert(ResolveSdlKeyChord("Ctrl", sc) && sc == std::vector<int>{SDL_SCANCODE_LCTRL});
    assert(ResolveSdlKeyChord("Shift", sc) && sc == std::vector<int>{SDL_SCANCODE_LSHIFT});
    assert(ResolveSdlKeyChord("Alt", sc) && sc == std::vector<int>{SDL_SCANCODE_LALT});
    assert(ResolveSdlKeyChord("Cmd", sc) && sc == std::vector<int>{SDL_SCANCODE_LGUI});
    assert(ResolveSdlKeyChord("Gui", sc) && sc == std::vector<int>{SDL_SCANCODE_LGUI});

    // Multi-key modifier chords (case-insensitive aliases).
    assert(ResolveSdlKeyChord("Ctrl+Shift+C", sc) &&
           sc == (std::vector<int>{SDL_SCANCODE_LCTRL, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_C}));
    assert(ResolveSdlKeyChord("ctrl+shift+c", sc) &&
           sc == (std::vector<int>{SDL_SCANCODE_LCTRL, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_C}));
    assert(ResolveSdlKeyChord("Cmd+A", sc) && sc == (std::vector<int>{SDL_SCANCODE_LGUI, SDL_SCANCODE_A}));
    assert(ResolveSdlKeyChord("Alt+F4", sc) && sc == (std::vector<int>{SDL_SCANCODE_LALT, SDL_SCANCODE_F4}));

    // Invalid names / malformed chords leave scancodes empty.
    const char* bad[] = {"", "UnknownKey", "Ctrl+", "+C", "Ctrl++C", "Ctrl+UnknownKey"};
    for (const char* b : bad) {
        assert(!ResolveSdlKeyChord(b, sc) && sc.empty());
    }
}

} // namespace

int main() {
    TestParse();
    TestHappyPath();
    TestTimeouts();
    TestCapture();
    TestExecutorOneShot();
    TestFromEnv();
    TestResolveSdlKeyChord();
    std::printf("guion: ok\n");
    return 0;
}
