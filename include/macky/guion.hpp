#pragma once

// In-game test scripts ("guiones"): a text file the game itself reads and runs step by step, unattended, so an
// agent can test a route of the game in ONE call (tools/macky correr --hasta "MACKY_GUION fin"). Generic: the
// parser, the step machine, timing, the log lines and the PNG capture live here; a game only supplies hooks
// (how a click / key reaches its input loop, its clocks, its own states and extra commands). Guide and the
// "Plantilla para otro juego" checklist: docs/guion.md.
//
// Mechanism studied in daisy's M64_TEST driver (referentes/daisy/runtime/m64/m64test.m, PolyForm NC: studied,
// not copied): drive the app from inside its own process and print one line per step for the test to read.
//
// Off unless MACKY_GUION=<path> is set: FromEnv() returns null and nothing runs (no thread, no pipe).
//
// Format (one step per line, '#' starts a comment, arguments split by spaces, "quoted" keeps spaces):
//   esperar 5s                     game clock (Hooks::game_seconds; virtual in macky games), also 500ms
//   esperar 120 cuadros            Presents that drew something (Hooks::drawn_frames)
//   esperar_log "texto" [60s]      a stdout/stderr line containing the text, after the step starts
//   esperar_draws 1000 [60s]       a Present with at least that many draw calls (Hooks::last_frame_draws)
//   esperar_estado <nombre> [60s]  the game's own predicate (Hooks::state)
//   clic <x> <y>                   left click at game (guest client) coordinates
//   clic_derecho <x> <y>           right click
//   tecla <nombre>                 press and release a key by SDL name (Escape, Return, Space, F1, A...)
//   escribir "texto"               text, as typed
//   captura <archivo.png> [10s]    the next drawn frame as a PNG (relative: under MACKY_GUION_SALIDA,
//                                  default /tmp/macky_guion); the line reports size and how much is not black
//   tope <N>s                      default limit for the esperar_* steps and captura from here on (120s)
//   salir                          ends the script ("fin ok") and asks the game to quit (Hooks::quit)
//   <comando del juego> args...    Hooks::commands
// [N s] limits are wall-clock seconds; a step that hits its limit fails.
//
// Log lines (stderr), what tools/macky correr watches:
//   MACKY_GUION inicio <n> pasos (<archivo>)
//   MACKY_GUION paso <i> va <comando ...>          when a step starts (to see where a run hangs)
//   MACKY_GUION paso <i> ok <detalle>
//   MACKY_GUION paso <i> fallo <detalle>
//   MACKY_GUION fin ok <n> pasos en <s> s   |   MACKY_GUION fin fallo paso <i>
// After a failure the script stops and Hooks::quit runs, so an unattended run always ends.
// esperar_log ignores lines that start with "MACKY_GUION" (a step's own "va" line would match itself).

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace macky::guion {

struct Step {
    int line = 0;                    // 1-based line in the file
    std::string command;
    std::vector<std::string> args;
    std::string Text() const;        // "command arg1 "arg 2"" as written back in the log
};

struct ParseResult {
    std::vector<Step> steps;
    int error_line = 0;              // 0 = no error
    std::string error;
    bool ok() const { return error_line == 0; }
};

// Splits and validates the built-in commands' arguments. `extra_commands` are accepted as is.
ParseResult Parse(const std::string& text, const std::vector<std::string>& extra_commands = {});

// "5s", "500ms", "2.5" -> seconds; false if it is not a duration.
bool ParseSeconds(const std::string& s, double* out);

// "Ctrl+Shift+C" -> SDL names of the held modifiers in press order ("Left Ctrl", "Left Shift") and the key ("C").
// Prefixes (any case): Ctrl, Shift, Alt (Option), Cmd. A name without them ("Escape", "Keypad +") is the key alone.
void SplitKeyChord(const std::string& name, std::vector<std::string>* modifiers, std::string* key);

// Result of a game command (Hooks::commands); Pending = call again on the next Tick.
struct CommandResult {
    enum State { kOk, kPending, kFail } state = kOk;
    std::string detail;
    static CommandResult Ok(std::string d = {}) { return {kOk, std::move(d)}; }
    static CommandResult Pending() { return {kPending, {}}; }
    static CommandResult Fail(std::string d) { return {kFail, std::move(d)}; }
};

using FrameCallback = std::function<void(uint32_t width, uint32_t height, const uint32_t* bgra_pixels)>;

struct Hooks {
    // Clocks. game_seconds: the game's own time (virtual clock); unset = wall clock. wall_seconds: limits; unset =
    // steady_clock (tests inject a fake one).
    std::function<double()> game_seconds;
    std::function<double()> wall_seconds;
    std::function<uint64_t()> drawn_frames;      // Presents that drew something, since start
    std::function<uint64_t()> last_frame_draws;  // draw calls of the last Present
    // Input. Return false when it cannot be done yet (no window, executor still loading): the step retries on
    // the next Tick until its limit. For key: false also for an unknown key name (it then fails at the limit).
    std::function<bool(int x, int y, int button)> click;  // button 0 = left, 1 = right
    std::function<bool(const std::string& key_name)> key;
    std::function<bool(const std::string& text)> text;
    // The game's states: 1 = true now, 0 = not yet, -1 = unknown name (fails at once).
    std::function<int(const std::string& name)> state;
    // Asks for the next drawn frame; the callback may run on any thread. False = cannot capture.
    std::function<bool(FrameCallback cb)> request_frame;
    // Ends the game cleanly (the same path as closing its window). Called once, after the "fin" line.
    std::function<void()> quit;
    // One line out (no newline). Unset = stderr, flushed.
    std::function<void(const std::string& line)> log;
    // Game commands: name -> handler(args, seconds since the step started).
    std::map<std::string, std::function<CommandResult(const std::vector<std::string>&, double elapsed)>> commands;
};

class Runner {
public:
    Runner(std::string name, std::vector<Step> steps, Hooks hooks);
    ~Runner();
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;

    // Advances as far as it can without blocking. Call it from the host's main loop (every iteration).
    void Tick();
    // Feeds one log line (thread safe). AttachStdTee() does it for stdout/stderr; tests call it directly.
    void FeedLogLine(const std::string& line);
    // Copies stdout and stderr into the runner (dev_console's LogTee: still written where they went before).
    bool AttachStdTee();

    bool Finished() const { return state_ != State::kRunning; }
    bool Failed() const { return state_ == State::kFailed; }
    size_t CurrentStep() const { return index_; }   // 0-based
    std::string OutputDir() const { return out_dir_; }

private:
    enum class State { kRunning, kDone, kFailed };
    void Log(const std::string& line);
    void StartStep();
    void FinishStep(bool ok, const std::string& detail);
    void End();
    double Wall() const;
    double Game() const;
    bool RunStep(const Step& s);   // true = finished (ok or failed)
    std::string ResolveOutput(const std::string& path) const;
    void PullTees();

    std::string name_;
    std::vector<Step> steps_;
    Hooks hooks_;
    std::string out_dir_;
    State state_ = State::kRunning;
    size_t index_ = 0;
    bool step_started_ = false;
    double step_wall0_ = 0, step_game0_ = 0, run_wall0_ = 0;
    uint64_t step_frames0_ = 0;
    double default_limit_ = 120.0;
    bool quit_called_ = false;
    bool input_done_ = false;      // clic/tecla/escribir already delivered (no repeat)
    bool capture_asked_ = false;

    // Log lines seen since the current step started (esperar_log).
    std::mutex log_mu_;
    std::vector<std::string> log_lines_;
    // Capture handed over by the game thread.
    std::mutex cap_mu_;
    bool cap_ready_ = false;
    uint32_t cap_w_ = 0, cap_h_ = 0;
    std::vector<uint32_t> cap_px_;
    std::shared_ptr<bool> alive_;  // a late capture callback after destruction does nothing

    struct Tees;
    std::unique_ptr<Tees> tees_;
};

// MACKY_GUION=<path>: reads and parses it and returns a runner (already logged "inicio"), or null when unset.
// A file that cannot be read or parsed logs "MACKY_GUION fallo ..." + "fin fallo", calls hooks.quit and returns
// null. `attach_tee` copies stdout/stderr into it for esperar_log.
std::unique_ptr<Runner> FromEnv(Hooks hooks, bool attach_tee = true);

// Default input hooks for SDL games: push SDL_KEYDOWN/KEYUP (by SDL key name) and the typed text into SDL's
// queue, so they go through the game's own event loop in order with the keys. A chord ("Ctrl+Shift+C",
// SplitKeyChord) presses its modifiers first and releases them last.
std::function<bool(const std::string&)> SdlKeyHook();
// The text goes as an SDL user event of type SdlTextEventType(), not SDL_TEXTINPUT: sdl2-compat 2.32 crashes
// (null SDL3 event) when a program pushes SDL_TEXTINPUT. The game's loop hands it to the same code as
// SDL_TEXTINPUT with TakeSdlText (macky::game::X86HostInput does).
std::function<bool(const std::string&)> SdlTextHook();
// The user event type SdlTextHook pushes; 0 until the first SdlTextHook() (no script, no type registered).
uint32_t SdlTextEventType();
// The UTF-8 text of one such event (its user.data1); frees it, so call it once per event.
std::string TakeSdlText(void* data1);

// Fraction (0..1) of pixels that are not black (RGB all below 8): a quick "did it draw" number for the log.
double NonBlackFraction(uint32_t width, uint32_t height, const uint32_t* bgra);

} // namespace macky::guion
