#pragma once

// In-game test scripts ("guiones"): a text file the game itself reads and runs step by step, unattended, so an
// agent can test a route of the game in ONE call (tools/macky run --until "MACKY_GUION fin"). Generic: the
// parser, the step machine, timing, the log lines and the PNG capture live here; a game only supplies hooks
// (how a click / key reaches its input loop, its clocks, its own states and extra commands). Guide and the
// "template for another game" checklist: docs/guion.md.
//
// Mechanism studied in daisy's M64_TEST driver (referentes/daisy/runtime/m64/m64test.m, PolyForm NC: studied,
// not copied): drive the app from inside its own process and print one line per step for the test to read.
//
// Off unless MACKY_GUION=<path> is set: FromEnv() returns null and nothing runs (no thread, no pipe).
//
// Format (one step per line, '#' starts a comment, arguments split by spaces, "quoted" keeps spaces):
//   wait 5s                        game clock (Hooks::game_seconds; virtual in macky games), also 500ms
//   wait 120 frames                Presents that drew something (Hooks::drawn_frames)
//   wait_log "text" [60s]          a stdout/stderr line containing the text, after the step starts
//   wait_draws 1000 [60s]          a Present with at least that many draw calls (Hooks::last_frame_draws)
//   wait_state <name> [60s]        the game's own predicate (Hooks::state)
//   click <x> <y>                  left click at game (guest client) coordinates
//   right_click <x> <y>            right click
//   key <name>                     press and release a key or '+'-separated chord by SDL name
//                                  (Escape, Return, Space, F1, A, Ctrl+Shift+C, Cmd+A...)
//   type "text"                    text, as typed
//   capture <file.png> [10s]       the next drawn frame as a PNG (relative: under MACKY_GUION_SALIDA,
//                                  default /tmp/macky_guion); the line reports size and how much is not black
//   limit <N>s                     default limit for the wait_* steps and capture from here on (120s)
//   quit                           ends the script ("end ok") and asks the game to quit (Hooks::quit)
//   <game command> args...         Hooks::commands
// The Spanish words (esperar, esperar_log, esperar_draws, esperar_estado, clic, clic_derecho, tecla,
// escribir, captura, tope, salir, cuadros/cuadro) are accepted as aliases for one transition.
// [N s] limits are wall-clock seconds; a step that hits its limit fails.
//
// Log lines (stderr), what tools/macky run watches:
//   MACKY_GUION start <n> steps (<file>)
//   MACKY_GUION step <i> running <command ...>     when a step starts (to see where a run hangs)
//   MACKY_GUION step <i> ok <detail>
//   MACKY_GUION step <i> fail <detail>
//   MACKY_GUION end ok <n> steps in <s> s   |   MACKY_GUION end fail step <i>
// After a failure the script stops and Hooks::quit runs, so an unattended run always ends.
// wait_log ignores lines that start with "MACKY_GUION" (a step's own "running" line would match itself).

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
    bool input_done_ = false;      // click/key/type already delivered (no repeat)
    bool capture_asked_ = false;

    // Log lines seen since the current step started (wait_log).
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

// MACKY_GUION=<path>: reads and parses it and returns a runner (already logged "start"), or null when unset.
// A file that cannot be read or parsed logs "MACKY_GUION fail ..." + "MACKY_GUION end fail step 0", calls
// hooks.quit and returns null. `attach_tee` copies stdout/stderr into it for wait_log.
std::unique_ptr<Runner> FromEnv(Hooks hooks, bool attach_tee = true);

// Resolves a key name or '+'-separated modifier chord ("Escape", "Keypad +", "Ctrl+Shift+C", "Cmd+A")
// into the ordered list of SDL_Scancode values to press (and release in reverse order). Tries
// SDL_GetScancodeFromName on the whole string first so names containing '+' (e.g. "Keypad +") keep
// working; otherwise splits on '+' and maps Ctrl/Shift/Alt/Cmd/Gui to Left Ctrl/Shift/Alt/GUI.
// Returns false (and empties `scancodes`) if any part is empty or unknown.
bool ResolveSdlKeyChord(const std::string& name, std::vector<int>& scancodes);

// Default input hooks for SDL games: SdlKeyHook pushes SDL_KEYDOWN/KEYUP (single keys and '+'-separated
// modifier chords) into SDL's queue so they take the real keyboard's path.
// SdlTextHook pushes SDL_TEXTINPUT into SDL's queue; note that Homebrew's sdl2-compat 2.32.76 segfaults
// on synthetic SDL_PushEvent(SDL_TEXTINPUT), so X86GuionHooks/X64GuionHooks use game::PostText instead.
std::function<bool(const std::string&)> SdlKeyHook();
std::function<bool(const std::string&)> SdlTextHook();

// Fraction (0..1) of pixels that are not black (RGB all below 8): a quick "did it draw" number for the log.
double NonBlackFraction(uint32_t width, uint32_t height, const uint32_t* bgra);

} // namespace macky::guion
