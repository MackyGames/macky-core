// In-game test scripts: parser and step machine (see include/macky/guion.hpp and docs/guion.md).

#include "macky/guion.hpp"

#include "macky/d3d9_softraster.hpp"
#include "macky/dev_console.hpp"

#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace macky::guion {

namespace {

constexpr const char* kTag = "MACKY_GUION";

bool Tokenize(const std::string& line, std::vector<std::string>* out, std::string* err) {
    out->clear();
    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        while (i < n && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) ++i;
        if (i >= n || line[i] == '#') break;
        std::string tok;
        if (line[i] == '"') {
            ++i;
            bool closed = false;
            while (i < n) {
                if (line[i] == '\\' && i + 1 < n && (line[i + 1] == '"' || line[i + 1] == '\\')) {
                    tok += line[i + 1];
                    i += 2;
                } else if (line[i] == '"') {
                    closed = true;
                    ++i;
                    break;
                } else {
                    tok += line[i++];
                }
            }
            if (!closed) {
                *err = "unclosed quotes";
                return false;
            }
        } else {
            while (i < n && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') tok += line[i++];
        }
        out->push_back(tok);
    }
    return true;
}

bool ParseInt(const std::string& s, long* out) {
    if (s.empty()) return false;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (!end || *end != '\0') return false;
    *out = v;
    return true;
}

std::string Quote(const std::string& s) {
    if (!s.empty() && s.find_first_of(" \t\"") == std::string::npos) return s;
    std::string q = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') q += '\\';
        q += c;
    }
    return q + "\"";
}

std::string Fmt(const char* f, double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), f, v);
    return buf;
}

bool MakeDirs(const std::string& dir) {
    if (dir.empty()) return true;
    std::string cur;
    std::stringstream ss(dir);
    std::string part;
    if (dir[0] == '/') cur = "/";
    while (std::getline(ss, part, '/')) {
        if (part.empty()) continue;
        cur += part + "/";
        if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
    }
    return true;
}

// English command words and their Spanish aliases accepted for backward compatibility.
bool IsWait(const std::string& c) { return c == "wait" || c == "esperar"; }
bool IsWaitLog(const std::string& c) { return c == "wait_log" || c == "esperar_log"; }
bool IsWaitDraws(const std::string& c) { return c == "wait_draws" || c == "esperar_draws"; }
bool IsWaitState(const std::string& c) { return c == "wait_state" || c == "esperar_estado"; }
bool IsClick(const std::string& c) { return c == "click" || c == "clic"; }
bool IsRightClick(const std::string& c) { return c == "right_click" || c == "clic_derecho"; }
bool IsKey(const std::string& c) { return c == "key" || c == "tecla"; }
bool IsType(const std::string& c) { return c == "type" || c == "escribir"; }
bool IsCapture(const std::string& c) { return c == "capture" || c == "captura"; }
bool IsLimit(const std::string& c) { return c == "limit" || c == "tope"; }
bool IsQuit(const std::string& c) { return c == "quit" || c == "salir"; }
bool IsFramesWord(const std::string& w) { return w == "frames" || w == "frame" || w == "cuadros" || w == "cuadro"; }

} // namespace

std::string Step::Text() const {
    std::string t = command;
    for (const auto& a : args) t += " " + Quote(a);
    return t;
}

bool ParseSeconds(const std::string& s, double* out) {
    if (s.empty()) return false;
    std::string num = s;
    double scale = 1.0;
    if (num.size() > 2 && num.compare(num.size() - 2, 2, "ms") == 0) {
        num.resize(num.size() - 2);
        scale = 0.001;
    } else if (num.back() == 's') {
        num.pop_back();
    }
    if (num.empty()) return false;
    char* end = nullptr;
    const double v = std::strtod(num.c_str(), &end);
    if (!end || *end != '\0' || !(v >= 0) || !std::isfinite(v)) return false;
    *out = v * scale;
    return true;
}

ParseResult Parse(const std::string& text, const std::vector<std::string>& extra_commands) {
    ParseResult r;
    std::stringstream ss(text);
    std::string line;
    int ln = 0;
    auto fail = [&](const std::string& e) {
        r.error_line = ln;
        r.error = e;
        r.steps.clear();
        return r;
    };
    while (std::getline(ss, line)) {
        ++ln;
        std::vector<std::string> tok;
        std::string err;
        if (!Tokenize(line, &tok, &err)) return fail(err);
        if (tok.empty()) continue;
        Step s;
        s.line = ln;
        s.command = tok[0];
        s.args.assign(tok.begin() + 1, tok.end());
        const auto& c = s.command;
        const size_t na = s.args.size();
        double d = 0;
        long v = 0;
        // Optional trailing limit ("60s") of the wait_* steps and capture.
        auto opt_limit = [&](size_t at) { return na <= at || ParseSeconds(s.args[at], &d); };
        if (IsWait(c)) {
            if (na == 1 && ParseSeconds(s.args[0], &d)) {
            } else if (na == 2 && ParseInt(s.args[0], &v) && v >= 0 && IsFramesWord(s.args[1])) {
            } else {
                return fail("wait: use 'wait 5s' or 'wait 120 frames'");
            }
        } else if (IsWaitLog(c)) {
            if (na < 1 || na > 2 || s.args[0].empty() || !opt_limit(1)) return fail("wait_log: \"text\" [limit]");
        } else if (IsWaitDraws(c)) {
            if (na < 1 || na > 2 || !ParseInt(s.args[0], &v) || v < 1 || !opt_limit(1)) return fail("wait_draws: <N> [limit]");
        } else if (IsWaitState(c)) {
            if (na < 1 || na > 2 || !opt_limit(1)) return fail("wait_state: <name> [limit]");
        } else if (IsClick(c) || IsRightClick(c)) {
            long x = 0, y = 0;
            if (na != 2 || !ParseInt(s.args[0], &x) || !ParseInt(s.args[1], &y) || x < 0 || y < 0 || x > 65535 || y > 65535)
                return fail(std::string(IsRightClick(c) ? "right_click" : "click") + ": <x> <y> (game coordinates)");
        } else if (IsKey(c)) {
            if (na != 1) return fail("key: <name> (SDL name: Escape, Return, Space, F1, A...)");
        } else if (IsType(c)) {
            if (na != 1) return fail("type: \"text\"");
        } else if (IsCapture(c)) {
            if (na < 1 || na > 2 || !opt_limit(1)) return fail("capture: <file.png> [limit]");
        } else if (IsLimit(c)) {
            if (na != 1 || !ParseSeconds(s.args[0], &d) || d <= 0) return fail("limit: <N>s");
        } else if (IsQuit(c)) {
            if (na != 0) return fail("quit takes no arguments");
        } else {
            bool known = false;
            for (const auto& e : extra_commands) known = known || e == c;
            if (!known) return fail("unknown command: " + c);
        }
        r.steps.push_back(std::move(s));
    }
    return r;
}

double NonBlackFraction(uint32_t width, uint32_t height, const uint32_t* bgra) {
    const uint64_t n = static_cast<uint64_t>(width) * height;
    if (!bgra || n == 0) return 0.0;
    uint64_t lit = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint32_t p = bgra[i];
        if ((p & 0xF8u) || ((p >> 8) & 0xF8u) || ((p >> 16) & 0xF8u)) ++lit;
    }
    return static_cast<double>(lit) / static_cast<double>(n);
}

// ---- Runner ----

struct Runner::Tees {
    devconsole::LogRing* ring = nullptr;  // leaked with its tees: they live for the process (dev_console does the same)
    uint64_t seen = 0;
};

Runner::Runner(std::string name, std::vector<Step> steps, Hooks hooks)
    : name_(std::move(name)), steps_(std::move(steps)), hooks_(std::move(hooks)), alive_(std::make_shared<bool>(true)) {
    const char* out = std::getenv("MACKY_GUION_SALIDA");
    out_dir_ = (out && *out) ? out : "/tmp/macky_guion";
    run_wall0_ = Wall();
    Log(std::string(kTag) + " start " + std::to_string(steps_.size()) + " steps (" + name_ + ")");
    if (steps_.empty()) End();
}

Runner::~Runner() { *alive_ = false; }

double Runner::Wall() const {
    if (hooks_.wall_seconds) return hooks_.wall_seconds();
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double Runner::Game() const { return hooks_.game_seconds ? hooks_.game_seconds() : Wall(); }

void Runner::Log(const std::string& line) {
    if (hooks_.log) {
        hooks_.log(line);
    } else {
        std::fprintf(stderr, "%s\n", line.c_str());
        std::fflush(stderr);
    }
}

void Runner::FeedLogLine(const std::string& line) {
    if (line.compare(0, std::strlen(kTag), kTag) == 0) return;
    std::lock_guard<std::mutex> lk(log_mu_);
    if (log_lines_.size() > 20000) log_lines_.erase(log_lines_.begin(), log_lines_.begin() + 10000);
    log_lines_.push_back(line);
}

bool Runner::AttachStdTee() {
    if (tees_) return true;
    auto t = std::make_unique<Tees>();
    t->ring = new devconsole::LogRing(4000);
    bool ok = (new devconsole::LogTee)->Attach(STDERR_FILENO, t->ring);
    ok = (new devconsole::LogTee)->Attach(STDOUT_FILENO, t->ring) && ok;
    t->seen = t->ring->TotalLines();
    tees_ = std::move(t);
    return ok;
}

void Runner::PullTees() {
    if (!tees_) return;
    uint64_t total = 0;
    for (const auto& l : tees_->ring->LinesSince(tees_->seen, &total)) FeedLogLine(l);
    tees_->seen = total;
}

std::string Runner::ResolveOutput(const std::string& path) const {
    if (!path.empty() && path[0] == '/') return path;
    return out_dir_ + "/" + path;
}

void Runner::StartStep() {
    const Step& s = steps_[index_];
    step_started_ = true;
    step_wall0_ = Wall();
    step_game0_ = Game();
    step_frames0_ = hooks_.drawn_frames ? hooks_.drawn_frames() : 0;
    input_done_ = false;
    capture_asked_ = false;
    {
        std::lock_guard<std::mutex> lk(log_mu_);
        log_lines_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(cap_mu_);
        cap_ready_ = false;
        cap_px_.clear();
    }
    Log(std::string(kTag) + " step " + std::to_string(index_ + 1) + " running " + s.Text());
}

void Runner::FinishStep(bool ok, const std::string& detail) {
    const std::string n = std::to_string(index_ + 1);
    const double took = Wall() - step_wall0_;
    Log(std::string(kTag) + " step " + n + (ok ? " ok " : " fail ") + detail + Fmt(" (%.1f s)", took));
    step_started_ = false;
    if (!ok) {
        state_ = State::kFailed;
        Log(std::string(kTag) + " end fail step " + n);
        End();
        return;
    }
    ++index_;
    if (index_ >= steps_.size()) {
        state_ = State::kDone;
        End();
    }
}

void Runner::End() {
    if (state_ == State::kRunning) state_ = State::kDone;
    if (state_ == State::kDone)
        Log(std::string(kTag) + " end ok " + std::to_string(steps_.size()) + " steps in " + Fmt("%.1f", Wall() - run_wall0_) + " s");
    if (!quit_called_) {
        quit_called_ = true;
        // A script that ends without 'quit' leaves the game running (an agent may want to look); a failure
        // always quits so an unattended run ends.
        const bool ended_with_quit = !steps_.empty() && index_ >= steps_.size() && IsQuit(steps_.back().command);
        if ((state_ == State::kFailed || ended_with_quit) && hooks_.quit) hooks_.quit();
    }
}

void Runner::Tick() {
    if (state_ != State::kRunning) return;
    PullTees();
    // Several instant steps (click, key...) may run in one Tick; waits return and resume next time.
    for (int guard = 0; guard < 64 && state_ == State::kRunning; ++guard) {
        if (!step_started_) StartStep();
        const size_t before = index_;
        if (!RunStep(steps_[index_])) return;
        if (index_ == before && state_ == State::kRunning) return;  // should not happen: RunStep finished it
    }
}

bool Runner::RunStep(const Step& s) {
    const std::string& c = s.command;
    const double waited = Wall() - step_wall0_;
    double limit = default_limit_;
    auto limit_at = [&](size_t i) {
        double d = 0;
        if (s.args.size() > i && ParseSeconds(s.args[i], &d)) limit = d;
    };
    auto over = [&]() { return waited >= limit; };

    if (IsWait(c)) {
        double secs = 0;
        if (s.args.size() == 1 && ParseSeconds(s.args[0], &secs)) {
            const double g = Game() - step_game0_;
            if (g >= secs) { FinishStep(true, Fmt("game clock +%.2f s", g)); return true; }
            return false;
        }
        const uint64_t want = std::strtoull(s.args[0].c_str(), nullptr, 10);
        if (!hooks_.drawn_frames) { FinishStep(false, "the game does not report frames (Hooks::drawn_frames)"); return true; }
        const uint64_t got = hooks_.drawn_frames() - step_frames0_;
        if (got >= want) { FinishStep(true, std::to_string(got) + " frames"); return true; }
        return false;
    }
    if (IsLimit(c)) {
        ParseSeconds(s.args[0], &default_limit_);
        FinishStep(true, Fmt("%.1f s", default_limit_));
        return true;
    }
    if (IsWaitLog(c)) {
        limit_at(1);
        {
            std::lock_guard<std::mutex> lk(log_mu_);
            for (const auto& l : log_lines_) {
                if (l.find(s.args[0]) != std::string::npos) {
                    std::string shown = l.size() > 160 ? l.substr(0, 160) + "..." : l;
                    // The matched line itself must not contain the failure word twice over: keep it, it is data.
                    log_lines_.clear();
                    FinishStep(true, "line: " + shown);
                    return true;
                }
            }
            log_lines_.clear();
        }
        if (over()) { FinishStep(false, "not seen: " + Quote(s.args[0]) + Fmt(" in %.0f s", limit)); return true; }
        return false;
    }
    if (IsWaitDraws(c)) {
        limit_at(1);
        if (!hooks_.last_frame_draws) { FinishStep(false, "the game does not report draws (Hooks::last_frame_draws)"); return true; }
        const uint64_t want = std::strtoull(s.args[0].c_str(), nullptr, 10);
        const uint64_t got = hooks_.last_frame_draws();
        if (got >= want) { FinishStep(true, std::to_string(got) + " draws in the last frame"); return true; }
        if (over()) { FinishStep(false, "the last frame has " + std::to_string(got) + " draws" + Fmt(" after %.0f s", limit)); return true; }
        return false;
    }
    if (IsWaitState(c)) {
        limit_at(1);
        if (!hooks_.state) { FinishStep(false, "the game defines no states (Hooks::state)"); return true; }
        const int v = hooks_.state(s.args[0]);
        if (v < 0) { FinishStep(false, "unknown state: " + s.args[0]); return true; }
        if (v > 0) { FinishStep(true, s.args[0]); return true; }
        if (over()) { FinishStep(false, s.args[0] + Fmt(" not reached in %.0f s", limit)); return true; }
        return false;
    }
    if (IsClick(c) || IsRightClick(c) || IsKey(c) || IsType(c)) {
        bool done = false;
        std::string what;
        if (IsKey(c)) {
            if (!hooks_.key) { FinishStep(false, "the game does not take keys (Hooks::key)"); return true; }
            done = hooks_.key(s.args[0]);
            what = s.args[0];
        } else if (IsType(c)) {
            if (!hooks_.text) { FinishStep(false, "the game does not take text (Hooks::text)"); return true; }
            done = hooks_.text(s.args[0]);
            what = Quote(s.args[0]);
        } else {
            if (!hooks_.click) { FinishStep(false, "the game does not take clicks (Hooks::click)"); return true; }
            const int x = std::atoi(s.args[0].c_str()), y = std::atoi(s.args[1].c_str());
            done = hooks_.click(x, y, IsClick(c) ? 0 : 1);
            what = "(" + s.args[0] + "," + s.args[1] + ")" + Fmt(" t=%.2f s", Game());
        }
        if (done) { FinishStep(true, what); return true; }
        if (over()) { FinishStep(false, what + " could not be delivered" + Fmt(" in %.0f s", limit)); return true; }
        return false;
    }
    if (IsCapture(c)) {
        limit = 10.0;
        limit_at(1);
        if (!hooks_.request_frame) { FinishStep(false, "the game does not capture (Hooks::request_frame)"); return true; }
        if (!capture_asked_) {
            std::weak_ptr<bool> alive = alive_;
            capture_asked_ = hooks_.request_frame([this, alive](uint32_t w, uint32_t h, const uint32_t* px) {
                auto a = alive.lock();
                if (!a || !*a || !px || w == 0 || h == 0) return;
                std::lock_guard<std::mutex> lk(cap_mu_);
                cap_px_.assign(px, px + static_cast<size_t>(w) * h);
                cap_w_ = w;
                cap_h_ = h;
                cap_ready_ = true;
            });
            if (!capture_asked_) {
                if (over()) { FinishStep(false, "the game could not request the frame"); return true; }
                return false;
            }
        }
        std::vector<uint32_t> px;
        uint32_t w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lk(cap_mu_);
            if (cap_ready_) {
                px.swap(cap_px_);
                w = cap_w_;
                h = cap_h_;
                cap_ready_ = false;
            }
        }
        if (px.empty()) {
            if (over()) { FinishStep(false, Fmt("no frame drawn in %.0f s", limit)); return true; }
            return false;
        }
        const std::string path = ResolveOutput(s.args[0]);
        const size_t slash = path.find_last_of('/');
        if (slash != std::string::npos && !MakeDirs(path.substr(0, slash))) {
            FinishStep(false, "could not create the folder for " + path);
            return true;
        }
        if (!softraster::WritePng(path, w, h, px.data())) { FinishStep(false, "could not write " + path); return true; }
        const double lit = NonBlackFraction(w, h, px.data());
        FinishStep(true, path + " " + std::to_string(w) + "x" + std::to_string(h) + Fmt(" non-black %.0f%%", lit * 100.0));
        return true;
    }
    if (IsQuit(c)) {
        FinishStep(true, "asking the game to quit");
        return true;
    }
    auto it = hooks_.commands.find(c);
    if (it == hooks_.commands.end()) { FinishStep(false, "command without a handler: " + c); return true; }
    const CommandResult r = it->second(s.args, waited);
    if (r.state == CommandResult::kPending) {
        if (over()) { FinishStep(false, c + Fmt(" did not finish in %.0f s", limit)); return true; }
        return false;
    }
    FinishStep(r.state == CommandResult::kOk, r.detail.empty() ? c : r.detail);
    return true;
}

std::unique_ptr<Runner> FromEnv(Hooks hooks, bool attach_tee) {
    const char* path = std::getenv("MACKY_GUION");
    if (!path || !*path) return nullptr;
    auto say = [&](const std::string& l) {
        if (hooks.log) hooks.log(l);
        else { std::fprintf(stderr, "%s\n", l.c_str()); std::fflush(stderr); }
    };
    std::ifstream in(path);
    if (!in) {
        say(std::string(kTag) + " fail could not read " + path);
        say(std::string(kTag) + " end fail step 0");
        if (hooks.quit) hooks.quit();
        return nullptr;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    std::vector<std::string> extra;
    for (const auto& kv : hooks.commands) extra.push_back(kv.first);
    ParseResult pr = Parse(ss.str(), extra);
    if (!pr.ok()) {
        say(std::string(kTag) + " fail " + path + " line " + std::to_string(pr.error_line) + ": " + pr.error);
        say(std::string(kTag) + " end fail step 0");
        if (hooks.quit) hooks.quit();
        return nullptr;
    }
    auto r = std::make_unique<Runner>(path, std::move(pr.steps), std::move(hooks));
    if (attach_tee && !r->AttachStdTee()) std::fprintf(stderr, "%s warning: no log copy, wait_log will see nothing\n", kTag);
    return r;
}

} // namespace macky::guion
